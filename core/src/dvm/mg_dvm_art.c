/*
 * libcore's own classes as the boot class path: what Android's runtime does
 * for them inside itself.
 *
 * libcore's bytecode is interpreted like any other. Its native methods are of
 * two kinds. Most are in libcore's own libraries (libjavacore.so,
 * libopenjdk.so), which register theirs when they are loaded: guest code,
 * which the linker loads like an app's. The rest are the runtime's, because
 * they are about what only a runtime knows -- an object's class and identity,
 * the text of a string, the calling thread, the stack, fields by offset --
 * and this file is those, written against Android 9's own source
 * (the .cc files of art/runtime/native at android-9.0.0_r47): the same classes, the same
 * signatures, the same answers where an answer makes sense here.
 *
 * It is also what else the runtime owns of those classes: the fields of a
 * Class object that bytecode reads, the java.lang.Thread of a thread, and the
 * order things are started in (mg_dvm_art_start).
 *
 * What is not here is in docs/JAVA.md: reflection beyond what libcore itself
 * uses, annotations, class loaders, proxies. Nothing is collected, so the
 * natives that are about the collector (most of VMRuntime) do nothing.
 */
#include "../artvm/mg_artvm.h"
#include "mg_dvm_internal.h"

#include <math.h>
#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../mg_core.h"
#ifdef MG_WP81
#include "mg_wp81_start.h"
#endif

const char *megler_data_dir(void);

#define N(name) static void name(mg_jcall *c)

static bool npe(const char *what) { return mg_dvm_throw("java/lang/NullPointerException", "%s", what); }

/* A class name as Java prints it: dots for slashes. */
static mg_jobj *dotted(const char *name)
{
    char *text = mg_strdup(name), *p;
    mg_jobj *s;
    for (p = text; *p; p++)
        if (*p == '/') *p = '.';
    s = mg_dvm_new_string(text);
    free(text);
    return s;
}

static void set_int(mg_jobj *o, const char *name, i32 v)
{
    mg_jvalue x;
    x.j = 0;
    x.i = v;
    mg_dvm_set_field(o, name, x);
}

static void set_long(mg_jobj *o, const char *name, i64 v)
{
    mg_jvalue x;
    x.j = v;
    mg_dvm_set_field(o, name, x);
}

static void set_obj(mg_jobj *o, const char *name, mg_jobj *v)
{
    mg_jvalue x;
    x.j = 0;
    x.l = v;
    mg_dvm_set_field(o, name, x);
}

static mg_jvalue get(mg_jobj *o, const char *name)
{
    mg_jvalue x;
    x.j = 0;
    mg_dvm_get_field(o, name, &x);
    return x;
}

/*
 * Service APK loaders are explicit: they share platform classes, never a client's libraries. Scopes 1 to 31 are theirs (the
 * native linker keeps a service's APK by its scope, ld/mg_ld.c); 32 on are child scopes (below), whose loaders are kept here too.
 * Each of the app's other processes is one of them for good, an ended one too (megler.Processes): Chrome 158 starts one for
 * its renderer, a spare one and each utility process, and ends them as it goes -- ten in its first two and a half minutes on
 * 0.1.0.769, where 15 were all there was.
 */
#define SERVICE_SCOPES 32
#define MAX_SCOPES MG_LD_MAX_SCOPES
static mg_jobj *g_service_loaders[MAX_SCOPES];
static char *g_service_apks[SERVICE_SCOPES]; /* the APK each one opened, by the name the app knows it under */
/*
 * Other loaders over a service's APK: microG makes a PathClassLoader over its own APK for each of its dynamite modules a client
 * loads (DynamiteContextFactory.createClassLoader), whose classes on Android are microG's, apart from the client's. Here such
 * a loader is the service loader's scope under another name: its classes are the service's, its native libraries the
 * service's (a class's loader, as Java and System.loadLibrary see it, is the service loader). Before, the APK's classes were
 * put on the client's one class path, where the client's own classes of the same names won (Play Store's
 * ScionActivityInfo, without the field microG's measurement module reads) and conscrypt's natives were looked for in the
 * client's APK (Sberbank's ProviderInstaller: UnsatisfiedLinkError).
 */
#define MAX_ALIASES 32
static mg_jobj *g_alias_loaders[MAX_ALIASES];
static int g_alias_scopes[MAX_ALIASES];
/*
 * Child scopes: the classes of a loader a service's code makes over an APK of a module's own (Google Play services' Chimera
 * and Dynamite modules: a DelegateLastClassLoader, or a PathClassLoader of its own that looks in its own files first, whose
 * parent is the service's loader, another module's, or a filter over them or the boot class path), and of any
 * DelegateLastClassLoader, are a namespace of their own. A name is looked for among the platform's classes first, then, for
 * a loader that looks in its own files first (a DelegateLastClassLoader, or one that overrides loadClass), in its own files
 * and then in its parent's scope; for one that asks its parent first, the other way round (mg_dvm_class.c, definition).
 * Before, such a module's classes went on the app's one class path, where the app's classes of the same short obfuscated
 * names won: Google Play services 17's ads module called a kk.a of Play Store's (NoSuchMethodError), and 26's modules ended
 * Play Store 53 with "Cannot cast ruh to algy" and a NoSuchMethodError of j$.util.Objects. A loader whose parents reach the
 * app's own and that asks its parent first (an app's plug-in) still puts its classes on the app's path, as before; one whose
 * loadClass is the app's own gets a scope of its own files first (child_scope_for: Bilibili's Tribe bundles, issue #73).
 */
static int g_child_parent[MAX_SCOPES];         /* its parent's scope: 0 the app's, -1 the boot class path's alone */
static bool g_child[MAX_SCOPES], g_child_own_first[MAX_SCOPES];
/* Which child scopes are an isolated split's (mg_dvm_isolated_split) or an app's plug-in's: their native libraries are their
   parent's, the app's. */
static bool g_child_split[MAX_SCOPES];
bool mg_dvm_scope_child(int scope, int *parent, bool *own_first)
{
    if (scope < SERVICE_SCOPES || scope >= MAX_SCOPES || !g_child[scope]) return false;
    *parent = g_child_parent[scope];
    *own_first = g_child_own_first[scope];
    return true;
}
int mg_dvm_scope_root(int scope)
{
    int depth;
    for (depth = 0; depth < MAX_SCOPES && scope >= SERVICE_SCOPES && scope < MAX_SCOPES && g_child[scope]; depth++) scope = g_child_parent[scope];
    return scope > 0 ? scope : 0;
}
/*
 * The linker's scope for the native code of a class scope (mg_ld_set_scope): its own, but for an isolated split's, which has
 * no libraries of its own -- the linker has the split's with the app's (run/mg_run.c) -- that of the scope it is under. A
 * native method of Chrome's split "chrome" is in libchrome.so, which its base loaded.
 */
int mg_dvm_library_scope(int scope)
{
    int depth;
    for (depth = 0; depth < MAX_SCOPES && scope >= SERVICE_SCOPES && scope < MAX_SCOPES && g_child[scope] && g_child_split[scope]; depth++)
        scope = g_child_parent[scope];
    return scope > 0 ? scope : 0;
}
int mg_dvm_loader_scope(mg_jobj *loader) {
    int i;
    if (!loader) return 0;
    for (i = 1; i < MAX_SCOPES; i++) if (g_service_loaders[i] == loader) return i;
    for (i = 0; i < MAX_ALIASES; i++) if (g_alias_loaders[i] == loader) return g_alias_scopes[i];
    return 0;
}
mg_jobj *mg_dvm_scope_loader(int scope) { return scope > 0 && scope < MAX_SCOPES ? g_service_loaders[scope] : NULL; }
static mg_dvm_field *loader_parent_field(void)
{
    static mg_dvm_field *parent;
    if (!parent) {
        mg_dvm_class *cl = mg_dvm_find_class("java/lang/ClassLoader");
        parent = cl ? mg_dvm_find_field(cl, "parent", false) : NULL;
        if (!cl) mg_dvm_clear_pending();
    }
    return parent;
}
/*
 * A dex a loader of a service's own made (Google Play services' DroidGuard: a DexClassLoader over the VM's APK it downloads,
 * its parent Google Play services' loader) is the app's to the runtime, scope 0; its code is still the service's, which on
 * Android runs in a process of the service's. Its loader's parents say whose: the first one that is a service's loader.
 * Kept once there is a loader to ask (one opened before it has its loader is asked again).
 */
int mg_dvm_dex_process_scope(mg_dvm_dex *d)
{
    mg_dvm_field *parent;
    mg_jobj *l;
    int s = 0, depth;
    if (!d) return 0;
    if (d->scope > 0) return mg_dvm_scope_root(d->scope);
    if (d->process_scope_known) return d->process_scope;
    if (!d->loader) return 0;
    if (!(parent = loader_parent_field())) return 0;
    for (l = d->loader, depth = 0; l && depth < 16 && !(s = mg_dvm_loader_scope(l)); depth++) l = mg_dvm_slots(l)[parent->slot].l;
    d->process_scope = (u8)s;
    d->process_scope_known = true;
    return s;
}
void mg_dvm_loader_roots(void (*fn)(mg_jobj *, void *), void *user) {
    int i;
    for (i = 1; i < MAX_SCOPES; i++) if (g_service_loaders[i]) fn(g_service_loaders[i], user);
    /* (Kept for good, as the table holds them by address: microG keeps each module's loader for good itself.) */
    for (i = 0; i < MAX_ALIASES; i++) if (g_alias_loaders[i]) fn(g_alias_loaders[i], user);
    for (i = 0; i < (int)mg_dvm_dex_count(); i++) {
        mg_dvm_dex *d = mg_dvm_dex_at((u32)i);
        if (d && d->loader) fn(d->loader, user);
    }
}
/* The scope of the service loader that opened this APK, or 0. */
static int service_apk_scope(const char *source)
{
    int i;
    for (i = 1; i < SERVICE_SCOPES; i++) if (g_service_apks[i] && !strcmp(g_service_apks[i], source)) return i;
    return 0;
}

/* The same, for others: the scope whose service loader opened the APK of this guest path, or 0 (bionic/mg_libdl.c). */
int mg_dvm_service_apk_scope(const char *apk) { return apk ? service_apk_scope(apk) : 0; }

/* Whether a loader puts dex files of its own on the app's path: the app's, or a plug-in loader of the app's. */
static bool loader_on_app_path(mg_jobj *l)
{
    u32 i, n = mg_dvm_dex_count();
    if (l == g_dvm.app_loader) return true;
    for (i = 0; i < n; i++) {
        mg_dvm_dex *d = mg_dvm_dex_at(i);
        if (d && d->scope == 0 && d->loader == l) return true;
    }
    return false;
}
/*
 * The scope the classes a loader asks its parent for come from: a service's or a child's scope, 0 the app's (its loader or a
 * plug-in's), -1 the boot class path's alone. Through a loader of no files of its own (a filter, as Google Play services'
 * are), the first loader among its fields that says another than the boot class path. -2 when nothing says.
 */
static int reached_scope(mg_jobj *l, int depth)
{
    mg_dvm_field *parent = loader_parent_field();
    mg_dvm_class *cl = mg_dvm_find_class("java/lang/ClassLoader");
    for (; depth < 16; depth++) {
        mg_dvm_class *k;
        int s, i;
        if (!l) return -1;
        if ((s = mg_dvm_loader_scope(l)) > 0) return s;
        if (loader_on_app_path(l)) return 0;
        k = mg_dvm_class_of(l);
        if (!strcmp(k->name, "java/lang/BootClassLoader")) return -1;
        for (; k && k != cl; k = k->super)
            for (i = 0; i < k->nifields; i++) {
                mg_jobj *v;
                int r;
                if (k->ifields[i].type[0] != 'L') continue;
                v = mg_dvm_slots(l)[k->ifields[i].slot].l;
                if (!v || v == l || !cl || !mg_dvm_is_instance(v, cl) || (parent && v == mg_dvm_slots(l)[parent->slot].l)) continue;
                if ((r = reached_scope(v, depth + 1)) >= 0) return r;
            }
        if (!parent) return -2;
        l = mg_dvm_slots(l)[parent->slot].l;
    }
    return -2;
}
/*
 * Whether a plug-in loader's loadClass is the app's own code: either of the two, loadClass(String) too -- the one ART calls
 * to resolve a class the loader's code names, which Bilibili's Tribe bundle loaders override (issue #73). (The names are
 * interned: mg_dvm_find_virtual compares the pointers.)
 */
static bool own_load_class(mg_jobj *loader)
{
    static const char *const sigs[] = { "(Ljava/lang/String;Z)Ljava/lang/Class;", "(Ljava/lang/String;)Ljava/lang/Class;" };
    size_t i;
    for (i = 0; i < MG_COUNT(sigs); i++) {
        mg_dvm_method *m = mg_dvm_find_virtual(mg_dvm_class_of(loader), mg_dvm_intern("loadClass"), mg_dvm_intern(sigs[i]));
        mg_dvm_clear_pending();
        if (m && m->cls && strcmp(m->cls->name, "java/lang/ClassLoader") && m->cls->dex && m->cls->dex->app) return true;
    }
    return false;
}
/* Whether a loader looks in its own files before its parent: a DelegateLastClassLoader, or one whose loadClass is its own. */
static bool looks_in_own_files_first(mg_jobj *loader)
{
    mg_dvm_class *k = mg_dvm_class_of(loader);
    mg_dvm_method *m;
    for (; k; k = k->super) if (!strcmp(k->name, "dalvik/system/DelegateLastClassLoader")) return true;
    m = mg_dvm_find_virtual(mg_dvm_class_of(loader), "loadClass", "(Ljava/lang/String;Z)Ljava/lang/Class;");
    mg_dvm_clear_pending();
    return m && m->cls && strcmp(m->cls->name, "java/lang/ClassLoader");
}
/*
 * The child scope a loader's files go in (above): its own once made, `*made` when made now (and to be let go if the file
 * has no DEX in it after all: a split of native libraries alone); 0 when they go on the app's path. None before the app's
 * own loader is: the first PathClassLoader is that one, whose files are the app's. A loader over an isolated split (`split`)
 * has one too when its parent is the app's own loader, asking its parent first as Android's PathClassLoader does.
 */
static int child_scope_for(mg_jobj *loader, bool split, bool *made)
{
    mg_dvm_field *pf = loader_parent_field();
    mg_dvm_class *k;
    int s = mg_dvm_loader_scope(loader), parent, i, slot = -1;
    bool delegate_last = false, own_first, plugin = false;
    *made = false;
    if (s >= SERVICE_SCOPES && g_child[s]) return s;
    if (s > 0 || !pf || !g_dvm.app_loader) return 0;
    for (k = mg_dvm_class_of(loader); k; k = k->super) if (!strcmp(k->name, "dalvik/system/DelegateLastClassLoader")) delegate_last = true;
    parent = reached_scope(mg_dvm_slots(loader)[pf->slot].l, 0);
    if (parent > 0 || parent == -1) own_first = looks_in_own_files_first(loader);
    else if (delegate_last) { own_first = true; parent = 0; }
    else if (split && parent == 0) own_first = looks_in_own_files_first(loader);
    /* A plug-in loader of the app's whose loadClass is its own, over the app's loader: on Android such a loader's code finds
       what its loadClass gives -- Bilibili's Tribe bundles' looks in the bundle before the app, and a bundle's classes of
       names the app has too are the bundle's (issue #73: com.bilibili.lib.blrouter.internal.generated.d, the app's taken,
       NoSuchMethodError). On the app's path the app's of those names were taken. */
    else if (parent == 0 && own_load_class(loader)) own_first = plugin = true;
    else return 0;
    mg_dvm_lock();
    for (i = SERVICE_SCOPES; i < MAX_SCOPES && slot < 0; i++)
        if (!g_service_loaders[i]) slot = i;
    if (slot > 0) {
        g_child_parent[slot] = parent;
        g_child_own_first[slot] = own_first;
        g_child_split[slot] = split || plugin;   /* (the native code of both is the app's: mg_dvm_library_scope) */
        g_child[slot] = true;
        g_service_loaders[slot] = loader;
    }
    mg_dvm_unlock();
    if (slot < 0) {
        mg_warn("dvm: no scope left for a %s: its classes go on the app's path", mg_dvm_class_of(loader)->name);
        return 0;
    }
    *made = true;
    return slot;
}
static void child_scope_release(int slot)
{
    mg_dvm_lock();
    g_child[slot] = g_child_split[slot] = false;
    g_service_loaders[slot] = NULL;
    mg_dvm_unlock();
}
/* A loader made over a service's APK becomes another name of its scope: false when the table is full. */
static bool alias_loader(mg_jobj *loader, int scope, const char *source)
{
    mg_jvalue parent, merged, size;
    int i, free_slot = -1;
    bool known = false;
    mg_dvm_lock();
    for (i = 0; i < MAX_ALIASES && !known; i++) {
        if (g_alias_loaders[i] == loader) known = true;
        else if (!g_alias_loaders[i] && free_slot < 0) free_slot = i;
    }
    if (!known && free_slot >= 0) {
        g_alias_loaders[free_slot] = loader;
        g_alias_scopes[free_slot] = scope;
    }
    mg_dvm_unlock();
    if (known) return true;
    if (free_slot < 0) return false;
    mg_info("dvm: a %s over %s: the classes of its scope %d", mg_dvm_class_of(loader)->name, source, scope);
    /* microG's filter of the classes a module takes from its client (FilteredClassLoader, the module's MERGED_CLASSES and
       MERGED_PACKAGES: Cronet's API) is not followed: those classes are microG's own here. Said, for when one is wanted. */
    parent.l = merged.l = NULL;
    size.i = 0;
    if (mg_dvm_get_field(loader, "parent", &parent) && parent.l && !strcmp(mg_dvm_class_of(parent.l)->name, "com/google/android/gms/chimera/container/FilteredClassLoader")) {
        int n = 0;
        if (mg_dvm_get_field(parent.l, "allowedClasses", &merged) && merged.l && mg_dvm_call_virtual(merged.l, "size", "()I", NULL, &size)) n += size.i;
        size.i = 0;
        if (mg_dvm_get_field(parent.l, "allowedPackages", &merged) && merged.l && mg_dvm_call_virtual(merged.l, "size", "()I", NULL, &size)) n += size.i;
        mg_dvm_clear_pending();
        if (n) mg_warn("dvm: the module's loader over %s names %d classes and packages to take from the app; they are the service's own here", source, n);
    }
    return true;
}
/* org.apache.http.legacy.dex's bytes, read once for every scope that has it (each read it again, 0.7 MB). */
static u8 *g_legacy_dex;
static size_t g_legacy_size;

/*
 * A service loader's scope, made over its APK: one of scopes 1 to 15, the APK's DEX files in it and its native libraries the
 * linker's for that scope. megler.ServiceClassLoader is a PathClassLoader, as Android's loader of a package's process is,
 * and its path list's DexFile opens the APK in its constructor (DexFile_openDexFileNative, below), which is where the scope
 * is made; openApk, which the loader calls next, makes it where that did not (a path libcore's File does not see). The scope,
 * or 0 with an exception thrown. A scope nothing was put in is free again: the loader asks twice when the APK cannot be read.
 */
static int service_scope_open(mg_jobj *loader, const char *path)
{
    char *host;
    char *legacy;
    u8 *legacy_dex;
    size_t legacy_size = 0;
    int scope, added = 0;
    mg_dvm_lock();
    for (scope = 1; scope < SERVICE_SCOPES && g_service_loaders[scope]; scope++);
    if (scope < SERVICE_SCOPES) g_service_loaders[scope] = loader;
    mg_dvm_unlock();
    if (scope == SERVICE_SCOPES) {
        mg_err("dvm: no class scope left for another service loader or process of the app's (%d in all): %s", SERVICE_SCOPES - 1, path);
        mg_dvm_throw("java/lang/IllegalStateException", "Too many service loaders");
        return 0;
    }
    host = mg_fs_host_path(path);
    if (!host || (added = mg_dvm_add_apk_scope(host, scope)) < 1 || !mg_ld_add_service_apk(host, scope)) {
        free(host);
        if (added < 1) {
            mg_dvm_lock();
            g_service_loaders[scope] = NULL;
            mg_dvm_unlock();
        }
        mg_dvm_throw("java/io/IOException", "Cannot load service APK %s", path);
        return 0;
    }
    free(host);
    /* A separately loaded service may declare Android's optional Apache HTTP
       library even when its client does not. Keep that library in the service
       scope so it cannot resolve client classes or displace client libraries. */
    mg_dvm_lock();
    legacy_dex = g_legacy_dex;
    legacy_size = g_legacy_size;
    mg_dvm_unlock();
    if (!legacy_dex) {
        legacy = mg_sprintf("%s/framework/org.apache.http.legacy.dex", g_dvm.android_root ? g_dvm.android_root : ".");
        legacy_dex = mg_file_read_all(legacy, &legacy_size);
        free(legacy);
        mg_dvm_lock();
        if (!g_legacy_dex && legacy_dex) {
            g_legacy_dex = legacy_dex;
            g_legacy_size = legacy_size;
        } else if (legacy_dex) {
            free(legacy_dex);
            legacy_dex = g_legacy_dex;
            legacy_size = g_legacy_size;
        }
        mg_dvm_unlock();
    }
    if (legacy_dex) mg_dvm_add_dex_scope(legacy_dex, legacy_size, "org.apache.http.legacy.dex", scope);
    g_service_apks[scope] = mg_strdup(path);
    return scope;
}

N(ServiceClassLoader_openApk) {
    const char *path = mg_dvm_string_utf8(c->args[0].l);
    int scope;
    if (!path) { npe("apk"); return; }
    /* (Its path list's DexFile has opened the APK, and made the scope, where libcore saw the file.) */
    scope = mg_dvm_loader_scope(c->self);
    if (scope < 1 || scope >= SERVICE_SCOPES || g_service_loaders[scope] != c->self) scope = service_scope_open(c->self, path);
    else if (!g_service_apks[scope]) { mg_dvm_throw("java/io/IOException", "Cannot load service APK %s", path); return; }
    c->ret.i = scope;
}
/* The app's shared libraries (android.test.base) in the scope of another of the app's processes, as its own loader has them
   (mg_dvm_add_app_libraries_scope): how many. */
N(ServiceClassLoader_addAppLibraries) {
    int scope = mg_dvm_loader_scope(c->self), added;
    if (scope < 1 || scope >= SERVICE_SCOPES || g_service_loaders[scope] != c->self) return;
    added = mg_dvm_add_app_libraries_scope(scope);
    if (added > 0) mg_info("dvm: class scope %d has the app's shared libraries too (%d), as its own class path has them", scope, added);
    c->ret.i = added;
}
N(ServiceClassLoader_findClassNative) {
    const char *given = mg_dvm_string_utf8(c->args[0].l);
    char *name, *p;
    mg_dvm_class *k;
    int scope = mg_dvm_loader_scope(c->self);
    if (!given) { npe("name"); return; }
    name = mg_strdup(given);
    for (p = name; *p; p++) if (*p == '.') *p = '/';
    if (!scope || !mg_dvm_class_exists_scope(name, scope)) mg_dvm_throw("java/lang/ClassNotFoundException", "%s", given);
    else { k = mg_dvm_find_class_scope(name, scope); if (k) c->ret.l = mg_dvm_mirror(k); }
    free(name);
}

/* ------------------------------------------------------------ Class objects */

/* Every interface a class's own list names, and theirs, each once. */
typedef struct iface_list {
    mg_dvm_class **v;
    int n, cap;
} iface_list;

static void flatten_interfaces(mg_dvm_class *c, iface_list *l)
{
    int i, k;
    for (i = 0; i < c->nifaces; i++) {
        mg_dvm_class *ic = c->ifaces[i];
        for (k = 0; k < l->n; k++)
            if (l->v[k] == ic) break;
        /* One already there has had its own interfaces taken too: going through them again only costs, and on a
           hierarchy where many interfaces share theirs it costs more at each level. */
        if (k < l->n) continue;
        if (l->n == l->cap) {
            int cap = l->cap ? l->cap * 2 : 64;
            mg_dvm_class **v = (mg_dvm_class **)realloc(l->v, sizeof(*v) * (size_t)cap);
            if (!v) return;
            l->v = v;
            l->cap = cap;
        }
        l->v[l->n++] = ic;
        flatten_interfaces(ic, l);
    }
}

/*
 * The fields of java.lang.Class that libcore's bytecode reads without asking
 * the runtime: what the class is (accessFlags, primitiveType), what is above
 * it (superClass, componentType), and every interface it implements, its
 * ancestors' included (ifTable: pairs, the interface and a table this
 * runtime has no use for), which is what Class.isAssignableFrom walks.
 */
static void fill_mirror(mg_jobj *m, mg_dvm_class *c)
{
    static const char prims[] = "ZBCSIJFDV";               /* Android numbers the primitive types from one in this order */
    iface_list all = { NULL, 0, 0 };
    mg_dvm_class *k;
    int i;
    set_int(m, "accessFlags", (i32)c->flags);
    set_int(m, "primitiveType", c->prim && strchr(prims, c->prim) ? (i32)(strchr(prims, c->prim) - prims) + 1 : 0);
    set_int(m, "dexClassDefIndex", c->dex ? (i32)c->def : 0xFFFF);
    set_int(m, "objectSize", (i32)(MG_DVM_HEADER + c->nslots * sizeof(mg_jvalue)));
    if (c->super) set_obj(m, "superClass", mg_dvm_mirror(c->super));
    if (c->component) set_obj(m, "componentType", mg_dvm_mirror(c->component));
    /* Each dynamically opened DEX names its defining loader; the original app uses its app loader. */
    if (c->scope) set_obj(m, "classLoader", mg_dvm_scope_loader(c->scope));
    else if (c->dex && c->dex->loader) set_obj(m, "classLoader", c->dex->loader);
    else if (c->dex && c->dex->app && g_dvm.app_loader) set_obj(m, "classLoader", g_dvm.app_loader);
    /* All of them, however many: a table of at most 128 left Avito's Dagger component, which has 826, not an instance of
       the 506th of its interface's 564 by Class.isInstance, and Avito ended at its start on a dependency it found missing. */
    for (k = c; k; k = k->super) flatten_interfaces(k, &all);
    if (all.n) {
        mg_jobj *table = mg_dvm_new_array("[Ljava/lang/Object;", all.n * 2);
        for (i = 0; table && i < all.n; i++) table->u.oarr.v[2 * i] = mg_dvm_mirror(all.v[i]);
        set_obj(m, "ifTable", table);
    }
    free(all.v);
}

/* ------------------------------------------------------------------ threads */

static mg_dvm_class *g_thread_class;
static volatile i32 g_thread_count;
#ifdef MG_WP81
static volatile i32 g_java_starting;
#endif

/*
 * java.lang.Thread's fields the runtime reads and writes as threads start, end and are interrupted, each found once. By name
 * each time (get, set_long) they took the runtime's lock to intern the name (mg_dvm_intern), which a thread linking classes
 * holds, and the collector's stops: a thread's start passed it twice, in start() and on the new thread before its run(),
 * and its end three times more. Its subclasses' instances have them at the same place.
 */
enum { TF_NATIVE_PEER, TF_LOCK, TF_GROUP, TF_COUNT };
static mg_dvm_field *volatile g_thread_fields[TF_COUNT];

static mg_jvalue *thread_field(mg_jobj *peer, int which)
{
    static const char *const names[TF_COUNT] = { "nativePeer", "lock", "group" };
    mg_dvm_field *f = g_thread_fields[which];
    if (!f) {
        mg_dvm_class *c = mg_dvm_find_class("java/lang/Thread");
        f = c ? mg_dvm_find_field(c, names[which], false) : NULL;
        if (!f) return NULL;
        g_thread_fields[which] = f;
    }
    return f->slot < mg_dvm_class_of(peer)->nslots ? &mg_dvm_slots(peer)[f->slot] : NULL;
}

/* A Thread's field, read or written: by name for an object that is not the runtime's own (instance_slot's case). */
static mg_jvalue thread_get(mg_jobj *peer, int which)
{
    mg_jvalue *slot = peer && peer->dvm ? thread_field(peer, which) : NULL;
    mg_jvalue none;
    if (slot) return *slot;
    if (!peer) {
        none.j = 0;
        return none;
    }
    return get(peer, which == TF_NATIVE_PEER ? "nativePeer" : which == TF_LOCK ? "lock" : "group");
}

static void thread_set_peer_word(mg_jobj *peer, i64 v)
{
    mg_jvalue *slot = peer->dvm ? thread_field(peer, TF_NATIVE_PEER) : NULL;
    if (slot) slot->j = v;
    else set_long(peer, "nativePeer", v);
}

/*
 * The java.lang.Thread of a thread Java did not start, made as ART makes one
 * for a thread that attaches (Thread::CreatePeer and Runtime::
 * AttachCurrentThread in art/runtime): the constructor the runtime keeps for
 * it, then the group is told it runs. `name` NULL is the first such thread's
 * "main" and "Thread-N" after; `group` NULL the main group. NULL with an
 * exception pending.
 */
static mg_jobj *make_peer(const char *name, mg_jobj *in_group, bool daemon)
{
    mg_dvm_thread *t = mg_dvm_self();
    mg_dvm_method *ctor;
    mg_jvalue args[4], group, v;
    char made[32];
    mg_jobj *peer;
    if (!g_thread_class) g_thread_class = mg_dvm_find_class("java/lang/Thread");
    if (!g_thread_class || !mg_dvm_ensure_init(g_thread_class) || !mg_dvm_get_static("java/lang/ThreadGroup", "mainThreadGroup", &group)) return NULL;
    if (in_group && mg_dvm_instance_of(in_group, "java/lang/ThreadGroup")) group.l = in_group;
    peer = mg_dvm_alloc_object(g_thread_class);
    ctor = mg_dvm_find_method(g_thread_class, "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/String;IZ)V", false);
    if (!peer || !ctor) return NULL;
    /* Before its constructor runs: the constructor asks for the current thread, and must be given this one. */
    t->peer = peer;
    set_long(peer, "nativePeer", (i64)(mg_addr)t);
    if (mg_atomic_add(&g_thread_count, 1) == 1 && !name) mg_strlcpy(made, "main", sizeof(made));
    else snprintf(made, sizeof(made), "Thread-%u", (unsigned)t->id);
    memset(args, 0, sizeof(args));
    args[0].l = group.l;
    args[1].l = mg_dvm_new_string(name ? name : made);
    args[2].i = 5;                                               /* Thread.NORM_PRIORITY */
    args[3].z = daemon;
    if (!mg_dvm_invoke(ctor, peer, args, NULL)) {
        t->peer = NULL;
        return NULL;
    }
    /* The constructor counted it among the group's threads that have not started; this is the start. */
    v.j = 0;
    v.l = peer;
    if (group.l && !mg_dvm_call_virtual(group.l, "add", "(Ljava/lang/Thread;)V", &v, NULL)) mg_dvm_clear_pending();
    return peer;
}

/* The java.lang.Thread of the calling thread; made, in the main group, for a thread Java did not start. NULL with an exception pending. */
static mg_jobj *current_thread(void)
{
    mg_dvm_thread *t = mg_dvm_self();
    return t->peer ? t->peer : make_peer(NULL, NULL, false);
}

static mg_dvm_thread *thread_of(mg_jobj *peer) { return peer ? (mg_dvm_thread *)(mg_addr)thread_get(peer, TF_NATIVE_PEER).j : NULL; }

mg_thread *mg_dvm_host_of_peer(mg_jobj *peer)
{
    mg_dvm_thread *t;
    MG_ART_ROUTE(mg_artvm_host_of_peer(peer));
    t = thread_of(peer);
    /* (1 while it starts: nativeCreate's mark before the thread puts its own record there.) */
    return (mg_addr)t > 1 ? t->host : NULL;
}

/* The end of a thread as Java sees it: the group forgets it, it is no longer alive, and join() -- a wait on the thread's lock for as long as it is alive -- is told. */
static void end_peer(mg_jobj *peer)
{
    mg_jvalue v;
    mg_jobj *lock;
    v.j = 0;
    v.l = peer;
    if (thread_get(peer, TF_GROUP).l && !mg_dvm_call_virtual(thread_get(peer, TF_GROUP).l, "threadTerminated", "(Ljava/lang/Thread;)V", &v, NULL))
        mg_dvm_clear_pending();
    lock = thread_get(peer, TF_LOCK).l;
    if (lock) mg_dvm_monitor_enter(lock);
    thread_set_peer_word(peer, 0);
    if (lock) {
        mg_dvm_monitor_notify(lock, true);
        mg_dvm_monitor_exit(lock);
    }
}

bool mg_dvm_thread_attach(const char *name, mg_jobj *group, bool daemon)
{
    mg_dvm_thread *t;
    MG_ART_ROUTE(((void)group, mg_artvm_attach(name, daemon)));
    t = mg_dvm_self_attached();
    if (!g_dvm.running || !g_dvm.libcore || t->peer) return true;
    if (make_peer(name, group, daemon)) return true;
    mg_dvm_clear_pending();
    return false;
}

void mg_dvm_thread_detach(void)
{
    mg_dvm_thread *t;
    MG_ART_ROUTE_VOID(mg_artvm_detach());
    t = mg_dvm_self();
    mg_jobj *peer = t->peer, *e;
    mg_jvalue v;
    if (!g_dvm.running || !g_dvm.libcore || !peer) return;
    /* An exception nothing caught goes where Java sends one of a thread that ends with it. */
    e = mg_dvm_pending();
    if (e) {
        mg_dvm_clear_pending();
        v.j = 0;
        v.l = e;
        if (!mg_dvm_call_virtual(peer, "dispatchUncaughtException", "(Ljava/lang/Throwable;)V", &v, NULL)) mg_dvm_clear_pending();
    }
    end_peer(peer);
    t->peer = NULL;
}

/* What a thread Java starts is given: its Thread, and whose code started it (mg_dvm_thread.owner_scope). */
typedef struct started_thread {
    mg_jobj *peer;
    int owner_scope;
    i64 stack;                         /* the stack size the Thread asked for; 0 for the default */
    u64 asked;                         /* when start() asked for it (mg_time_monotonic_ns) */
    /* What ran from then on (started_ran): the layer's threads' cycles by priority, the machine's idle time, the process's. */
    u64 ran[MG_PRIO_RAN], idle, all, proc;
} started_thread;

/*
 * The census of the threads Java started, said every ten seconds with the main thread's lines (mg_dvm_thread_starts_say):
 * how many, how long each took from start() to its run(), and the steps of the slowest -- to its first instruction (the
 * host's thread made and given a core), its runtime's record (its frame stack, the runtime's lock), its guest's (its TLS,
 * its id under the threads' lock, its priority), and to run() -- with what held it up since its first instruction: the
 * layer's waits (a lock another thread held) and other threads' stops of it (the collector, the processor's profile, the
 * cores' observer), the rest its own running and its waits for a core. On Android a thread runs about a millisecond after
 * start(); Facebook's main thread waited 300 ms for each of four HandlerThreads in HandlerThread.getLooper (the HP Elite x3,
 * 878), which no line said the cause of.
 */
typedef struct start_steps {
    u64 total, host, self, guest, run; /* start() to run(), and each step's share of it, ns */
    u64 waited, stopped, tid_waited, gc;
    u32 stops;
    const char *tid_waited_for;
    char name[48];
    /* Its priority once its own (mg_thread_priority) and its nice value, the watch's lifts of it, and what ran meanwhile. */
    int level, nice;
    u32 lifts;
    bool ran_known;
    u64 ran[MG_PRIO_RAN], idle, all, proc;
} start_steps;
/* A HandlerThread's run() to its looper's notify, which getLooper() waits for: how long, and what held it up meanwhile. */
typedef struct looper_steps {
    u64 total, waited, stopped, gc;
    u32 stops;
    char name[48];
} looper_steps;
static struct {
    mg_lock lock;
    u32 n, over10, over100;
    u64 sum;
    start_steps slowest;
    u32 loopers;
    u64 looper_sum;
    looper_steps looper_slowest;
} g_starts = { MG_LOCK_INIT, 0, 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL, { 0 } }, 0, 0, { 0, 0, 0, 0, 0, { 0 } } };

/* Whether a Thread is an android.os.HandlerThread (or of a class made from one). */
static bool is_handler_thread(const mg_jobj *peer)
{
    const mg_dvm_class *cls;
    for (cls = peer ? mg_dvm_class_of(peer) : NULL; cls; cls = cls->super)
        if (cls->name && !strcmp(cls->name, "android/os/HandlerThread")) return true;
    return false;
}

static void start_seen(const mg_dvm_thread *t, const start_steps *steps)
{
    mg_lock_acquire(&g_starts.lock);
    g_starts.n++;
    g_starts.sum += steps->total;
    if (steps->total >= 10000000ull) g_starts.over10++;
    if (steps->total >= 100000000ull) g_starts.over100++;
    if (steps->total > g_starts.slowest.total) {
        g_starts.slowest = *steps;
        mg_dvm_thread_label(t, g_starts.slowest.name, sizeof(g_starts.slowest.name));
    }
    mg_lock_release(&g_starts.lock);
}

/* On a HandlerThread that notifies for the first time since its run() began (Object.notify, notifyAll): its looper is there. */
static void looper_notified(mg_dvm_thread *t)
{
    looper_steps l;
    u64 waited, stopped;
    u32 stops;
    l.total = mg_time_monotonic_ns() - t->looper_from;
    t->looper_from = 0;
    mg_thread_held_up(NULL, &waited, &stops, &stopped);
    l.waited = waited - t->looper_waited;
    l.stopped = stopped - t->looper_stopped;
    l.stops = stops - t->looper_stops;
    l.gc = mg_dvm_gc_waited_self() - t->looper_gc;
    mg_lock_acquire(&g_starts.lock);
    g_starts.loopers++;
    g_starts.looper_sum += l.total;
    if (l.total > g_starts.looper_slowest.total) {
        mg_dvm_thread_label(t, l.name, sizeof(l.name));
        g_starts.looper_slowest = l;
    }
    mg_lock_release(&g_starts.lock);
}

/* What start() and the thread's start saw of what ran meanwhile (started_thread, start_steps): taken at each end. */
static bool started_ran(u64 ran[MG_PRIO_RAN], u64 *idle, u64 *all, u64 *proc)
{
    const bool known = mg_thread_ran_by_priority(ran);
#ifdef MG_WP81
    /* No cycle census without the priority watcher. Avoid two system
       snapshots for every worker in a burst. Keep the wall clock timings. */
    if (!known) {
        *idle = *all = *proc = 0;
        return false;
    }
#endif
    mg_machine_cpu_ns(idle, all);
    *proc = mg_process_cpu_ns();
    return known;
}

/*
 * The slowest start's priority and what ran while it waited, for the census: its level (mg_thread_priority) and nice value,
 * the watch's lifts of it (mg_thread_watch_starved), the machine's cores idle and the process's share of them, and the
 * cycles of the layer's threads by the level they ran at -- who had the cores a thread below normal waited for.
 */
static void starts_priority_text(const start_steps *w, char *out, size_t size)
{
    static const char *const names[MG_PRIO_RAN] = { "lowest", "below normal", "normal", "above normal", "highest", "time-critical", "lifted" };
    const int lv = w->level < -2 ? -2 : w->level > 3 ? 3 : w->level;
    u64 cycles = 0;
    size_t at;
    int i;
    out[0] = 0;
    /* (The host's priorities are Windows'; elsewhere a thread's nice value is kept and nothing more.) */
    if (!MG_HOST_WINDOWS) return;
    at = (size_t)snprintf(out, size, "; it runs at %s priority (nice %d), lifted %u times", names[lv + 2], w->nice, (unsigned)w->lifts);
    if (!w->ran_known || at >= size) return;
    for (i = 0; i < MG_PRIO_RAN; i++) cycles += w->ran[i];
    if (w->all)
        at += (size_t)snprintf(out + at, size - at, "; meanwhile the cores %.0f%% idle, the process %.0f%% of them", 100.0 * (double)w->idle / (double)w->all,
                               100.0 * (double)w->proc / (double)w->all);
    if (!cycles || at >= size) return;
    at += (size_t)snprintf(out + at, size - at, "; the layer's threads' cycles");
    for (i = MG_PRIO_RAN - 1; i >= 0 && at < size; i--)
        if (w->ran[i] * 200 >= cycles) at += (size_t)snprintf(out + at, size - at, " %s %.0f%%", names[i], 100.0 * (double)w->ran[i] / (double)cycles);
}

void mg_dvm_thread_starts_say(void)
{
    start_steps w;
    looper_steps l;
    u32 n, over10, over100, loopers;
    u64 sum, looper_sum;
    char tid[120], looper[300], prio[400];
    mg_lock_acquire(&g_starts.lock);
    n = g_starts.n;
    over10 = g_starts.over10;
    over100 = g_starts.over100;
    sum = g_starts.sum;
    w = g_starts.slowest;
    loopers = g_starts.loopers;
    looper_sum = g_starts.looper_sum;
    l = g_starts.looper_slowest;
    g_starts.n = g_starts.over10 = g_starts.over100 = g_starts.loopers = 0;
    g_starts.sum = g_starts.looper_sum = 0;
    memset(&g_starts.slowest, 0, sizeof(g_starts.slowest));
    memset(&g_starts.looper_slowest, 0, sizeof(g_starts.looper_slowest));
    mg_lock_release(&g_starts.lock);
    if (!n && !loopers) return;
    tid[0] = looper[0] = 0;
    if (w.tid_waited) snprintf(tid, sizeof(tid), " (its id %.1f, the threads' lock held by %s)", (double)w.tid_waited / 1e6, w.tid_waited_for ? w.tid_waited_for : "?");
    starts_priority_text(&w, prio, sizeof(prio));
    if (loopers)
        snprintf(looper, sizeof(looper), "; %u HandlerThreads from run() to their looper's notify (what getLooper() waits for) %.1f ms on average, the slowest, "
                 "%s, %.1f ms, of it %.1f in the layer's waits (%.1f for a collection to end) and %.1f stopped %u times by other threads",
                 (unsigned)loopers, (double)looper_sum / (double)loopers / 1e6, l.name[0] ? l.name : "?", (double)l.total / 1e6, (double)l.waited / 1e6,
                 (double)l.gc / 1e6, (double)l.stopped / 1e6, (unsigned)l.stops);
    if (!n) {
        mg_info("threads: none started by Java in 10 s%s", looper);
        return;
    }
    mg_info("threads: %u started by Java in 10 s, from start() to run() %.1f ms on average (%u over 10 ms, %u over 100); the slowest, "
            "%s, %.1f ms: %.1f to its first instruction, %.1f its runtime's record, %.1f its guest's%s, %.1f to run(); from its first "
            "instruction on it waited %.1f ms in the layer's waits (%.1f for a collection to end) and was stopped %u times by other threads, %.1f ms%s%s",
            (unsigned)n, (double)sum / (double)n / 1e6, (unsigned)over10, (unsigned)over100, w.name[0] ? w.name : "?", (double)w.total / 1e6,
            (double)w.host / 1e6, (double)w.self / 1e6, (double)w.guest / 1e6, tid, (double)w.run / 1e6, (double)w.waited / 1e6, (double)w.gc / 1e6,
            (unsigned)w.stops, (double)w.stopped / 1e6, prio, looper);
}

/*
 * The class scope of the service whose code is starting a thread on this one: that of the innermost frame of an app's own code
 * or a service's (a pool's worker is started under the platform's frames, by the code that gave the pool its first task); with
 * none, this thread's own owner.
 */
static int starting_scope(void)
{
    mg_dvm_thread *self = mg_dvm_self();
    mg_dvm_frame *f;
    for (f = self->top; f; f = f->prev) {
        if (!f->m || !f->m->cls) continue;
        if (f->m->cls->scope > 0) return mg_dvm_scope_root(f->m->cls->scope);
        if (mg_dvm_class_is_app(f->m->cls)) return 0;
    }
    return self->owner_scope;
}

/*
 * A Thread's run(), its names interned once: mg_dvm_call_virtual interns them at each call, under the runtime's lock (which a
 * thread linking classes holds, and the collector's stops), on every new thread just before its first instruction.
 */
static bool run_peer(mg_jobj *peer)
{
    static const char *volatile run_name, *volatile run_sig;
    mg_dvm_method *m;
    if (!run_name || !run_sig) {
        run_sig = mg_dvm_intern("()V");
        run_name = mg_dvm_intern("run");
    }
    m = peer && peer->dvm ? mg_dvm_find_virtual(mg_dvm_class_of(peer), run_name, run_sig) : NULL;
    return m ? mg_dvm_invoke(m, peer, NULL, NULL) : mg_dvm_call_virtual(peer, "run", "()V", NULL, NULL);
}

/* A thread Java started: run(), what Java does with an exception nothing caught, and the word to whoever waits in join(). */
static MG_HOSTCB void thread_main(void *arg)
{
    started_thread *s = (started_thread *)arg;
#ifdef MG_WP81
    mg_atomic_add(&g_java_starting, -1);
#endif
    const u64 began = mg_time_monotonic_ns(), asked = s->asked;
    mg_jobj *peer = s->peer, *e;
    /* The frame stack: a thread's own size, or the whole when it asked for more than 1 MB of stack (deep recursion). */
    mg_dvm_thread *t = mg_dvm_self_sized(s->stack > (1 << 20) ? (s->stack / 4 > DVM_STACK_WORDS ? (size_t)(s->stack / 4) & ~(size_t)0x3FFF : DVM_STACK_WORDS)
                                                              : DVM_STACK_JAVA_WORDS);
    const u64 recorded = mg_time_monotonic_ns();
    u64 guest_done;
    start_steps steps;
    mg_jvalue v;
    t->owner_scope = s->owner_scope;
    memset(&steps, 0, sizeof(steps));
    memcpy(steps.ran, s->ran, sizeof(steps.ran));
    steps.idle = s->idle;
    steps.all = s->all;
    steps.proc = s->proc;
    free(s);
    /* One of the app's threads from the start: native methods run on it, and the guest's C library must know it. */
    {
        mg_gthread *g = mg_gthread_self();
        /* (Started by the classes of one of the app's isolated processes: that process's thread, which stops when it ends.) */
        int home = t->owner_scope > 0 ? mg_dvm_library_scope(t->owner_scope) : 0;
        if (home > 0 && mg_bionic_process_pid(home)) g->java_home = home;
        /*
         * At the priority of nice 0, as a thread pthread_create starts (mg_pthread.c) and as Process.setThreadPriority(0)
         * puts one (mg_gthread_set_nice): below the shell's while the app's threads give way to it. A Java thread kept the
         * host's default, normal, and so stood above every thread the app had set to 0 -- Facebook's main thread among them,
         * which Facebook puts back to 0 after each boost, below the app's hundreds of pool threads that never set a priority
         * (the HP Elite x3, 873).
         */
        if (mg_app_threads_give_way()) mg_thread_runs_app_code();
        steps.tid_waited = g->tid_waited_ns;
        steps.tid_waited_for = g->tid_waited_for;
        steps.nice = g->nice;
    }
    guest_done = mg_time_monotonic_ns();
    t->peer = peer;
    mg_atomic_add(&g_thread_count, 1);
    thread_set_peer_word(peer, (i64)(mg_addr)t);
    {
        const u64 now = mg_time_monotonic_ns();
        steps.total = now - asked;
        steps.host = began - asked;
        steps.self = recorded - began;
        steps.guest = guest_done - recorded;
        steps.run = now - guest_done;
        mg_thread_held_up(NULL, &steps.waited, &steps.stops, &steps.stopped);
        steps.gc = mg_dvm_gc_waited_self();
        steps.level = mg_thread_priority(NULL, &steps.lifts);
        {
            /* (What ran from start() to here: the differences of the counts start() took.) */
            u64 ran[MG_PRIO_RAN], idle, all, proc;
            int k;
            steps.ran_known = started_ran(ran, &idle, &all, &proc);
            for (k = 0; k < MG_PRIO_RAN; k++) steps.ran[k] = ran[k] - steps.ran[k];
            steps.idle = idle - steps.idle;
            steps.all = all - steps.all;
            steps.proc = proc - steps.proc;
        }
        start_seen(t, &steps);
        /* (A HandlerThread: its run() to its looper's notify is counted too, looper_notified.) */
        if (is_handler_thread(peer)) {
            t->looper_gc = steps.gc;
            t->looper_waited = steps.waited;
            t->looper_stops = steps.stops;
            t->looper_stopped = steps.stopped;
            t->looper_from = mg_time_monotonic_ns();
        }
    }
    if (!run_peer(peer)) {
        e = mg_dvm_pending();
        mg_dvm_clear_pending();
        v.j = 0;
        v.l = e;
        if (!mg_dvm_call_virtual(peer, "dispatchUncaughtException", "(Ljava/lang/Throwable;)V", &v, NULL)) mg_dvm_clear_pending();
    }
    end_peer(peer);
}

N(Thread_currentThread) { c->ret.l = current_thread(); }


N(Thread_nativeCreate)
{
    mg_jobj *peer = c->args[0].l;
    i64 stack = c->args[1].j;
    mg_thread *th;
    started_thread *s = (started_thread *)mg_alloc(sizeof(*s));
    s->peer = peer;
    s->stack = stack;
    s->owner_scope = starting_scope();
    started_ran(s->ran, &s->idle, &s->all, &s->proc);
    s->asked = mg_time_monotonic_ns();
    /* Alive from the moment start() returns, as Java promises; the thread puts its own state here when it runs. */
    thread_set_peer_word(peer, 1);
    /*
     * Java's frames are not on this stack (the frame stack holds them); it is only what C and native methods use, which the
     * guard in mg_dvm_invoke (c_stack_low, 48 KB above the bottom) turns into a catchable StackOverflowError before it runs
     * out. Measured deepest over a heavy app of 213 threads: 23 KB; Yandex Maps' 231 threads: 32 KB; the data app: 7 KB.
     * 160 KB leaves 112 KB above the guard, three and a half times the deepest, and, committed whole for Android code
     * (mg_thread_whole_stack), is memory and addresses: 256 KB each held 57 MB of Yandex Maps' 2 GB of addresses, where
     * Direct3D found no room left for a texture and the app ended in GL_OUT_OF_MEMORY (packages 489, 522). Compiled code's
     * calls (mg_dvm_jit_invoke) stop going deeper on this stack 32 KB above the guard. A thread that asks for more than 160 KB
     * still gets what it asked, for native code that wants a deep stack of its own.
     *
     * That is the phone's, whose memory is why it is small. On the 64-bit processors (desktop Windows' x64 and ARM64) a Java
     * thread has at least 1 MB, ART's own default: a page of a stack costs memory only once it is touched -- committed whole,
     * the untouched rest is the commit's alone -- and a 64-bit process has addresses to spare, where an app's native code
     * expects a Java thread's stack to be as deep as on Android. On Windows ARM64 each gets 64 KB more for an exception's
     * frame and the fault handler at its bottom (MG_STACK_FAULT_ROOM, mg_host.h).
     */
    {
        size_t least = MG_GUEST_LP64 ? (size_t)1 << 20 : (size_t)160 << 10;
#ifdef MG_WP81
        mg_jvalue name;
        const char *worker = NULL;
        if (mg_dvm_get_field(peer, "name", &name) && name.l && name.l->kind == MG_J_STRING &&
            name.l->u.str.len16 >= 10 && name.l->u.str.u16 && name.l->u.str.u16[0] == 'w')
            worker = mg_dvm_string_utf8(name.l);
        least = wp_java_stack(MG_GUEST_LP64 ? least : 0, worker);
        if (least > (160u << 10))
            mg_info("dvm: WebAssembly guest worker gets at least %u KB of native stack", (unsigned)(least >> 10));
        mg_atomic_add(&g_java_starting, 1);
#endif
        th = mg_thread_start(thread_main, s, (stack > (i64)least ? (size_t)stack : least) + MG_STACK_FAULT_ROOM, "java");
    }
    /* (An app's thread for the watch of starved threads from its start, not only once it runs: mg_thread_set_app.) */
    if (th && mg_app_threads_give_way()) mg_thread_set_app(th);
    if (!th) {
#ifdef MG_WP81
        mg_atomic_add(&g_java_starting, -1);
#endif
        free(s);
        thread_set_peer_word(peer, 0);
        mg_dvm_throw("java/lang/OutOfMemoryError", "a thread could not be started");
        return;
    }
    mg_thread_detach(th);
#ifdef MG_WP81
    /* Hand off a time slice only if several new Java workers still
       haven't entered. No wait or join while Thread.start holds a monitor. */
    if (g_java_starting >= 3) mg_thread_yield();
#endif
}

N(Thread_interrupted)
{
    mg_dvm_thread *t = mg_dvm_self();
    c->ret.z = t->interrupted;
    t->interrupted = false;
}

N(Thread_isInterrupted)
{
    mg_dvm_thread *t = thread_of(c->self);
    c->ret.z = (mg_addr)t > 1 && t->interrupted;
}

N(Thread_nativeInterrupt)
{
    mg_dvm_thread *t = thread_of(c->self);
    mg_jobj *lock = thread_get(c->self, TF_LOCK).l;
    if ((mg_addr)t > 1) t->interrupted = true;
    /*
     * A thread asleep or parked is waiting on its own lock (Thread.sleep): woken, it finds the flag. One waiting on another
     * object is woken from that wait (mg_dvm_monitor_interrupt) -- with the thread's lock held, which the thread's end
     * takes before its native peer is gone (end_peer): the peer read under it is there until the lock is let go.
     */
    if (lock) {
        mg_dvm_monitor_enter(lock);
        mg_dvm_monitor_notify(lock, true);
        t = thread_of(c->self);
        if ((mg_addr)t > 1) mg_dvm_monitor_interrupt(t);
        mg_dvm_monitor_exit(lock);
    }
}

N(Thread_nativeHoldsLock)
{
    /* Only the owner can notify: asked without disturbing anyone, since nobody waits for a signal that is not sent. */
    mg_jobj *o = c->args[0].l;
    if (!o) npe("holdsLock(null)");
    else if (mg_dvm_monitor_exit(o)) {
        mg_dvm_monitor_enter(o);
        c->ret.z = 1;
    }
}

/* An index into Thread.State: NEW, RUNNABLE once started, and TERMINATED once it has ended (its nativePeer gone, end_peer). */
N(Thread_nativeGetStatus) { c->ret.i = !c->args[0].z ? 0 : thread_of(c->self) ? 1 : 5; }
N(Thread_nothing) { (void)c; }
N(Thread_yield)
{
    (void)c;
    mg_thread_yield();
}

/* Thread.sleep: a wait on the thread's own lock, which the caller holds, so that an interrupt can end it. */
N(Thread_sleep)
{
    mg_dvm_thread *t = mg_dvm_self();
    i64 ms = c->args[1].j + (c->args[2].i ? 1 : 0);
    if (!c->args[0].l || !mg_dvm_monitor_wait(c->args[0].l, ms > 0 ? ms : 1)) mg_sleep_ns((u64)(ms > 0 ? ms : 1) * 1000000ull);
    if (t->interrupted) {
        t->interrupted = false;
        mg_dvm_throw("java/lang/InterruptedException", NULL);
    }
}

/* ------------------------------------------------------------------- Object */

N(Object_identityHashCodeNative) { c->ret.i = c->args[0].l ? (DVM_HASH_WORD(c->args[0].l) & 0x0FFFFFFF) : 0; }

N(Object_internalClone)
{
    mg_jobj *o = c->self, *copy;
    mg_dvm_class *k = mg_dvm_class_of(o);
    if (o->kind == MG_J_PRIM_ARRAY || o->kind == MG_J_OBJ_ARRAY) {
        copy = mg_dvm_alloc_array(k, mg_dvm_array_length(o));
        if (!copy) return;
        if (o->kind == MG_J_OBJ_ARRAY) memcpy(copy->u.oarr.v, o->u.oarr.v, sizeof(mg_jobj *) * o->u.oarr.len);
        else memcpy(copy->u.arr.data, o->u.arr.data, (size_t)o->u.arr.len * o->u.arr.esz);
    } else {
        copy = mg_dvm_alloc_object(k);
        if (!copy) return;
        memcpy(mg_dvm_slots(copy), mg_dvm_slots(o), sizeof(mg_jvalue) * k->nslots);
    }
    c->ret.l = copy;
}

static void not_owner(const char *what) { mg_dvm_throw("java/lang/IllegalMonitorStateException", "object not locked by thread before %s()", what); }

static void wait_on(mg_jcall *c, i64 ms)
{
    mg_dvm_thread *t = mg_dvm_self();
    if (!mg_dvm_monitor_wait(c->self, ms)) {
        not_owner("wait");
        return;
    }
    if (t->interrupted) {
        t->interrupted = false;
        mg_dvm_throw("java/lang/InterruptedException", NULL);
    }
}

N(Object_wait) { wait_on(c, 0); }
N(Object_waitJI) { wait_on(c, c->args[0].j + (c->args[1].i ? 1 : 0)); }
N(Object_notify)
{
    if (!mg_dvm_monitor_notify(c->self, false)) not_owner("notify");
    else if (mg_dvm_self()->looper_from) looper_notified(mg_dvm_self());
}
N(Object_notifyAll)
{
    if (!mg_dvm_monitor_notify(c->self, true)) not_owner("notifyAll");
    else if (mg_dvm_self()->looper_from) looper_notified(mg_dvm_self());
}

/* ------------------------------------------------------------------- String */

N(String_charAt)
{
    i32 i = c->args[0].i;
    if (i < 0 || i >= c->self->u.str.len16) mg_dvm_throw("java/lang/StringIndexOutOfBoundsException", "length=%d; index=%d", (int)c->self->u.str.len16, (int)i);
    else c->ret.c = c->self->u.str.u16[i];
}

N(String_compareTo)
{
    mg_jobj *o = c->args[0].l;
    const u16 *a = c->self->u.str.u16, *b;
    i32 na = c->self->u.str.len16, nb, i;
    if (!o) {
        npe("compareTo(null)");
        return;
    }
    b = o->u.str.u16;
    nb = o->u.str.len16;
    for (i = 0; i < na && i < nb; i++)
        if (a[i] != b[i]) {
            c->ret.i = (i32)a[i] - (i32)b[i];
            return;
        }
    c->ret.i = na - nb;
}

N(String_concat)
{
    mg_jobj *o = c->args[0].l, *s;
    i32 na = c->self->u.str.len16;
    if (!o) {
        npe("concat(null)");
        return;
    }
    if (!o->u.str.len16) {
        c->ret.l = c->self;
        return;
    }
    s = mg_dvm_alloc_string(NULL, na + o->u.str.len16);
    if (!s) return;
    memcpy(s->u.str.u16, c->self->u.str.u16, (size_t)na * 2);
    memcpy(s->u.str.u16 + na, o->u.str.u16, (size_t)o->u.str.len16 * 2);
    c->ret.l = s;
}

N(String_doReplace)
{
    mg_jobj *s = mg_dvm_alloc_string(c->self->u.str.u16, c->self->u.str.len16);
    i32 i;
    if (!s) return;
    for (i = 0; i < s->u.str.len16; i++)
        if (s->u.str.u16[i] == c->args[0].c) s->u.str.u16[i] = c->args[1].c;
    c->ret.l = s;
}

N(String_fastSubstring) { c->ret.l = mg_dvm_alloc_string(c->self->u.str.u16 + c->args[0].i, c->args[1].i); }

N(String_getCharsNoCheck)
{
    i32 start = c->args[0].i, end = c->args[1].i;
    mg_jobj *buf = c->args[2].l;
    memcpy((u16 *)buf->u.arr.data + c->args[3].i, c->self->u.str.u16 + start, (size_t)(end - start) * 2);
}

N(String_intern) { c->ret.l = mg_dvm_intern_string(c->self); }

N(String_toCharArray)
{
    mg_jobj *a = mg_dvm_new_array("[C", c->self->u.str.len16);
    if (a) memcpy(a->u.arr.data, c->self->u.str.u16, (size_t)c->self->u.str.len16 * 2);
    c->ret.l = a;
}

/* newStringFromBytes(byte[] data, int high, int offset, int count): each byte a character, under the same high byte. */
N(StringFactory_newStringFromBytes)
{
    mg_jobj *data = c->args[0].l, *s;
    i32 high = c->args[1].i, offset = c->args[2].i, count = c->args[3].i, i;
    if (!data) {
        npe("data == null");
        return;
    }
    if (offset < 0 || count < 0 || offset > (i32)data->u.arr.len - count) {
        mg_dvm_throw("java/lang/StringIndexOutOfBoundsException", "length=%d; regionStart=%d; regionLength=%d", (int)data->u.arr.len, (int)offset, (int)count);
        return;
    }
    s = mg_dvm_alloc_string(NULL, count);
    for (i = 0; s && i < count; i++) s->u.str.u16[i] = (u16)((high << 8) | ((u8 *)data->u.arr.data)[offset + i]);
    c->ret.l = s;
}

/* newStringFromChars(int offset, int count, char[] data): the caller has checked the range. */
N(StringFactory_newStringFromChars) { c->ret.l = mg_dvm_alloc_string((const u16 *)c->args[2].l->u.arr.data + c->args[0].i, c->args[1].i); }

N(StringFactory_newStringFromString)
{
    mg_jobj *o = c->args[0].l;
    if (!o) npe("toCopy == null");
    else c->ret.l = mg_dvm_alloc_string(o->u.str.u16, o->u.str.len16);
}

/* ------------------------------------------------ libcore.util.CharsetUtils */

static void bytes_to_chars(mg_jcall *c)
{
    const u8 *from = (const u8 *)c->args[0].l->u.arr.data + c->args[1].i;
    u16 *to = (u16 *)c->args[3].l->u.arr.data;
    i32 n = c->args[2].i, i;
    bool ascii = !strcmp(c->name, "asciiBytesToChars");
    for (i = 0; i < n; i++) to[i] = ascii && from[i] > 0x7F ? 0xFFFD : from[i];
}

static void chars_to_bytes(mg_jcall *c)
{
    const u16 *from = c->args[0].l->u.str.u16 + c->args[1].i;
    i32 n = c->args[2].i, i;
    u16 limit = !strcmp(c->name, "toAsciiBytes") ? 0x7F : 0xFF;
    mg_jobj *a = mg_dvm_new_array("[B", n);
    for (i = 0; a && i < n; i++) ((u8 *)a->u.arr.data)[i] = from[i] > limit ? '?' : (u8)from[i];
    c->ret.l = a;
}

N(CharsetUtils_toUtf8Bytes)
{
    const u16 *u = c->args[0].l->u.str.u16 + c->args[1].i;
    i32 n = c->args[2].i, i;
    size_t k = 0;
    u8 *out = (u8 *)mg_alloc((size_t)n * 3 + 4);
    mg_jobj *a;
    for (i = 0; i < n; i++) {
        u32 ch = u[i];
        if (ch >= 0xD800 && ch < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
            ch = 0x10000 + ((ch - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            i++;
            out[k++] = (u8)(0xF0 | (ch >> 18));
            out[k++] = (u8)(0x80 | ((ch >> 12) & 0x3F));
            out[k++] = (u8)(0x80 | ((ch >> 6) & 0x3F));
            out[k++] = (u8)(0x80 | (ch & 0x3F));
        } else if (ch >= 0xD800 && ch < 0xE000) {
            out[k++] = '?';                                      /* half a pair: Android writes a question mark */
        } else if (ch < 0x80) {
            out[k++] = (u8)ch;
        } else if (ch < 0x800) {
            out[k++] = (u8)(0xC0 | (ch >> 6));
            out[k++] = (u8)(0x80 | (ch & 0x3F));
        } else {
            out[k++] = (u8)(0xE0 | (ch >> 12));
            out[k++] = (u8)(0x80 | ((ch >> 6) & 0x3F));
            out[k++] = (u8)(0x80 | (ch & 0x3F));
        }
    }
    a = mg_dvm_new_array("[B", (i32)k);
    if (a) memcpy(a->u.arr.data, out, k);
    free(out);
    c->ret.l = a;
}

/* ------------------------------------------------------------------- System */

static void arraycopy_unchecked(mg_jcall *c)
{
    mg_jobj *src = c->args[0].l, *dst = c->args[2].l;
    memmove((u8 *)dst->u.arr.data + (size_t)c->args[3].i * dst->u.arr.esz, (const u8 *)src->u.arr.data + (size_t)c->args[1].i * src->u.arr.esz,
            (size_t)c->args[4].i * src->u.arr.esz);
}

N(System_arraycopy) { mg_dvm_arraycopy(c->args[0].l, c->args[1].i, c->args[2].l, c->args[3].i, c->args[4].i); }

/* ---------------------------------------------------------------- Throwable */

N(Throwable_nativeFillInStackTrace) { c->ret.l = mg_dvm_capture_stack(); }

/* The frames kept by nativeFillInStackTrace as StackTraceElements: class, method, file and line. */
static mg_jobj *stack_elements(mg_jobj *trace)
{
    mg_jobj *out;
    const i64 *v;
    i32 n, i;
    if (!trace || trace->kind != MG_J_PRIM_ARRAY || trace->u.arr.etype != 'J') return mg_dvm_new_array("[Ljava/lang/StackTraceElement;", 0);
    v = (const i64 *)trace->u.arr.data;
    n = (i32)(trace->u.arr.len / 2);
    out = mg_dvm_new_array("[Ljava/lang/StackTraceElement;", n);
    for (i = 0; out && i < n; i++) {
        const mg_dvm_method *m = (const mg_dvm_method *)(mg_addr)v[2 * i];
        const char *source = mg_dvm_dex_source(m->cls);
        mg_jvalue a[4];
        memset(a, 0, sizeof(a));
        a[0].l = dotted(m->cls->name);
        a[1].l = mg_dvm_new_string(m->name);
        a[2].l = source ? mg_dvm_new_string(source) : NULL;
        /* -2 is how a StackTraceElement says "a native method". */
        a[3].i = (m->flags & DVM_ACC_NATIVE) ? -2 : v[2 * i + 1] >= 0 ? mg_dvm_dex_line(m, (u32)v[2 * i + 1]) : -1;
        out->u.oarr.v[i] = mg_dvm_new("java/lang/StackTraceElement", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V", a);
        if (!out->u.oarr.v[i]) return NULL;
    }
    return out;
}

N(Throwable_nativeGetStackTrace) { c->ret.l = stack_elements(c->args[0].l); }

/* ------------------------------------------------------------------ VMStack */

N(VMStack_getStackClass2)
{
    /*
     * "The class of the caller's caller's caller" (art/runtime/native/dalvik_system_VMStack.cc walks three frames up from the
     * native method's own): asked by Reflection.getCallerClass() for the method that called it, to know who that one's caller is.
     */
    mg_dvm_frame *f = mg_dvm_self()->top;
    int up;
    for (up = 0; f && up < 3; up++) f = f->prev;
    c->ret.l = f ? mg_dvm_mirror(f->m->cls) : NULL;
}

/* The defining loader as Java sees it; boot classes have none. */
static mg_jobj *loader_of(const mg_dvm_class *k) {
    if (k->scope) return mg_dvm_scope_loader(k->scope);
    if (k->dex && k->dex->loader) return k->dex->loader;
    return mg_dvm_class_is_app(k) ? g_dvm.app_loader : NULL;
}

N(VMStack_getCallingClassLoader)
{
    /*
     * "The defining class loader of the caller's caller" (dalvik_system_VMStack.cc): two frames up from this native method's
     * own. System.loadLibrary asks it to know whose library is wanted, Class.forName whose classes.
     */
    mg_dvm_frame *f = mg_dvm_self()->top;
    int up;
    for (up = 0; f && up < 2; up++) f = f->prev;
    c->ret.l = f ? loader_of(f->m->cls) : NULL;
}

N(VMStack_getClosestUserClassLoader)
{
    /* The first loader up the stack that is not the boot class path's: the app's, if any code of the app is running. */
    mg_dvm_frame *f;
    for (f = mg_dvm_self()->top; f; f = f->prev) {
        if (loader_of(f->m->cls)) {
            c->ret.l = loader_of(f->m->cls);
            return;
        }
    }
    c->ret.l = NULL;
}

/*
 * The process, as Android has it, of the code that asks: the class scope of a service this process hosts or of another of the
 * app's processes (megler.Processes), 0 for the app's own. It is that of the innermost frame of an app's code or a service's
 * (the code of a loader a service made is the service's: mg_dvm_dex_process_scope); with none on the stack, the thread's
 * owner. The table of file locks asks (core/libcore-overlay/sun/nio/ch/FileLockTable.java): a file's lock is held against
 * the other processes, which here are in this one. And the list of security providers (sun.security.jca.Providers,
 * core/libcore-overlay/sun/security/jca/Providers.java.members): each of the app's processes has its own.
 */
N(code_scope)
{
    mg_dvm_thread *self = mg_dvm_self();
    mg_dvm_frame *f;
    for (f = self->top; f; f = f->prev) {
        mg_dvm_class *k = f->m ? f->m->cls : NULL;
        if (!k) continue;
        if (k->scope > 0) {
            c->ret.i = mg_dvm_scope_root(k->scope);
            return;
        }
        if (mg_dvm_class_is_app(k)) {
            c->ret.i = mg_dvm_dex_process_scope(k->dex);
            return;
        }
    }
    c->ret.i = self->owner_scope;
}

N(VMStack_getThreadStackTrace)
{
    mg_jobj *peer = c->args[0].l;
    /* Only of the calling thread: another's frames cannot be read while it runs. */
    c->ret.l = stack_elements(peer && peer == mg_dvm_self()->peer ? mg_dvm_capture_stack() : NULL);
}

/* ---------------------------------------------------------------- VMRuntime */

static const char *const k_boot_jars[] = { "core-oj", "core-libart", "conscrypt", "okhttp", "bouncycastle", "apache-xml" };

/*
 * The jars of the boot class path, as libcore knows them: /system/framework/core-oj.jar and the rest. Their bytecode is not read
 * from them (it is in the DEX files beside them); what libcore opens them for is what else they hold -- ICU4J's own
 * configuration is a file in core-libart.jar. Only those that are there are named.
 */
static int boot_jars(char out[][64], int cap)
{
    mg_stat st;
    size_t i;
    int n = 0;
    for (i = 0; i < MG_COUNT(k_boot_jars) && n < cap; i++) {
        char *host = mg_sprintf("%s/framework/%s.jar", g_dvm.android_root ? g_dvm.android_root : ".", k_boot_jars[i]);
        if (mg_path_stat(host, &st, NULL) && !st.is_dir) snprintf(out[n++], 64, "/system/framework/%s.jar", k_boot_jars[i]);
        free(host);
    }
    return n;
}

/* ------------------------------------------------------ the security providers */

#include "mg_dvm_art_dex.h"

/*
 * Android's list of security providers is conscrypt first ("AndroidOpenSSL":
 * digests, random numbers, ciphers, all over BoringSSL in its native
 * library), then libcore's own for certificate paths, then BouncyCastle, then
 * conscrypt's for TLS. libcore makes all of them when the first thing asks
 * for any, and takes one that cannot be made for a broken system: an
 * AssertionError in the static initialiser of sun.security.jca.Providers,
 * after which no MessageDigest, no SecureRandom and no UUID.randomUUID() can
 * be had for the life of the process.
 *
 * conscrypt's native library is not built. Until it is in the root, the
 * list is changed just before that initialiser runs: in conscrypt's first
 * place a provider of the runtime's own under conscrypt's name
 * (art/RuntimeProvider.smali says why the name: random bytes from the system,
 * BouncyCastle's digests, and SSLContexts whose connections fail with an
 * SSLException -- NoTlsContext.smali), then libcore's, then BouncyCastle, which has
 * MACs, ciphers and key derivation in Java. conscrypt's TLS provider is left
 * out, and with it the two properties that name its socket factories: there
 * is no TLS, and asking for it says so (NoSuchAlgorithmException) instead of
 * dying in a class that cannot start.
 */
static const char *g_providers_name, *g_timezone_name, *g_vmruntime_name, *g_conscrypt_platform_name;

/* Android 9 already negotiates ALPN, but its Platform bridge predates the
 * public SSLParameters API. Keep every original transfer (SNI, cipher order,
 * endpoint identification, etc.) and also transfer application protocols.
 * The additional public methods live in megler-libcore.dex. */
static mg_dvm_method g_ssl_parameters_original[4];

static void ssl_parameters_bridge(mg_jcall *c, int index)
{
    mg_jvalue protocols;
    mg_jobj *from, *to;
    if (!mg_dvm_invoke(&g_ssl_parameters_original[index], NULL, c->args, &c->ret)) return;
    from = c->args[(index & 1) ? 1 : 0].l;
    to = c->args[(index & 1) ? 0 : 1].l;
    protocols.j = 0;
    if (mg_dvm_call_virtual(from, "getApplicationProtocols", "()[Ljava/lang/String;", NULL, &protocols))
        mg_dvm_call_virtual(to, "setApplicationProtocols", "([Ljava/lang/String;)V", &protocols, NULL);
}

N(Platform_setSocketParameters) { ssl_parameters_bridge(c, 0); }
N(Platform_getSocketParameters) { ssl_parameters_bridge(c, 1); }
N(Platform_setEngineParameters) { ssl_parameters_bridge(c, 2); }
N(Platform_getEngineParameters) { ssl_parameters_bridge(c, 3); }

static void extend_ssl_parameters(mg_dvm_class *cls)
{
    static const mg_jhle_fn functions[] = {
        Platform_setSocketParameters, Platform_getSocketParameters,
        Platform_setEngineParameters, Platform_getEngineParameters
    };
    static const char *const signatures[] = {
        "(Ljavax/net/ssl/SSLParameters;Lcom/android/org/conscrypt/SSLParametersImpl;Lcom/android/org/conscrypt/AbstractConscryptSocket;)V",
        "(Ljavax/net/ssl/SSLParameters;Lcom/android/org/conscrypt/SSLParametersImpl;Lcom/android/org/conscrypt/ConscryptEngine;)V"
    };
    int i;
    mg_dvm_class *params = mg_dvm_find_class("javax/net/ssl/SSLParameters");
    if (!params || !mg_dvm_find_method(params, "getApplicationProtocols", "()[Ljava/lang/String;", false)) return;
    for (i = 0; i < 4; ++i) {
        mg_dvm_method *m = mg_dvm_find_method(cls, (i & 1) ? "getSSLParameters" : "setSSLParameters", signatures[i / 2], true);
        if (!m || !m->insns) continue;
        g_ssl_parameters_original[i] = *m;
        m->insns = NULL;
        m->ninsns = 0;
        m->flags |= DVM_ACC_NATIVE;
        g_ssl_parameters_original[i].nat = NULL;
        mg_dvm_native_of(m)->native = functions[i];
        m->nat->bound = true;
    }
}

static void set_security(mg_jobj *props, const char *key, const char *value)
{
    mg_jvalue a[2];
    memset(a, 0, sizeof(a));
    a[0].l = mg_dvm_new_string(key);
    a[1].l = value ? mg_dvm_new_string(value) : NULL;
    if (value) mg_dvm_call_virtual(props, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;", a, NULL);
    else mg_dvm_call_virtual(props, "remove", "(Ljava/lang/Object;)Ljava/lang/Object;", a, NULL);
}

static void give_timezone_getter(void);

/*
 * VMRuntime.runFinalization(timeout) is Java in libcore: it waits on FinalizerReference's list for the FinalizerDaemon, which
 * Android's runtime fills as it makes every finalizable object (FinalizerReference.add) and this one does not -- its
 * collector keeps its own list and finalizes on its reference thread (mg_dvm_gc.c). So the method is made a native one,
 * before VMRuntime is first used, that waits for that thread instead. Without it, System.runFinalization() threw
 * "AssertionError: newly-created live Sentinel not on list!".
 */
N(VMRuntime_runFinalization)
{
    (void)c;
    mg_dvm_gc_run_finalization();
}

static void own_run_finalization(mg_dvm_class *c)
{
    mg_dvm_method *m = mg_dvm_find_method(c, "runFinalization", "(J)V", true);
    if (!m) return;
    m->insns = NULL;
    m->ninsns = 0;
    m->flags |= DVM_ACC_NATIVE;
    mg_dvm_native_of(m)->native = VMRuntime_runFinalization;
    m->nat->bound = true;
}

static void before_init(mg_dvm_class *c)
{
    mg_jvalue props;
    if (c->name == g_conscrypt_platform_name) {
        extend_ssl_parameters(c);
        return;
    }
    if (c->name == g_timezone_name) {
        give_timezone_getter();
        return;
    }
    if (c->name == g_vmruntime_name) {
        own_run_finalization(c);
        return;
    }
    if (c->name != g_providers_name || g_dvm.conscrypt) return;
    props.j = 0;
    if (!mg_dvm_get_static("java/security/Security", "props", &props) || !props.l) {
        mg_dvm_clear_pending();
        return;
    }
    set_security(props.l, "security.provider.1", "megler.security.RuntimeProvider");
    set_security(props.l, "security.provider.2", "sun.security.provider.CertPathProvider");
    set_security(props.l, "security.provider.3", "com.android.org.bouncycastle.jce.provider.BouncyCastleProvider");
    set_security(props.l, "security.provider.4", NULL);
    set_security(props.l, "ssl.SocketFactory.provider", NULL);
    set_security(props.l, "ssl.ServerSocketFactory.provider", NULL);
    mg_dvm_clear_pending();
    mg_info("java: conscrypt's native library is not in the Android root: digests are BouncyCastle's, random numbers the system's, and there is no TLS"
            " (a connection that asks for it fails with an SSLException)");
}

N(SystemRandom_engineNextBytes)
{
    mg_jobj *bytes = c->args[0].l;
    if (!bytes) mg_dvm_throw("java/lang/NullPointerException", "bytes == null");
    else mg_random(bytes->u.arr.data, (size_t)bytes->u.arr.len);
}

/* ------------------------------------------------------------ the time zone */

/*
 * java.util.TimeZone's default zone is the phone's. libcore asks for its name in three places (TimeZone.getDefaultRef):
 * a TimezoneGetter if the runtime gave it one, the file /etc/timezone, and failing both it says GMT. Android gives it the
 * getter -- the framework's start installs one that reads the property persist.sys.timezone -- and that is what is done
 * here, just before TimeZone's static initialiser runs, which is before anything can ask: the getter is the runtime's own
 * class (art/PhoneTimeZone.smali) and its one method answers what the shell said (mg_timezone_id). With nothing said it
 * answers null and libcore goes on to GMT, as it did when there was no getter.
 *
 * A name tzdata does not have is GMT too -- TimeZone.getTimeZone never fails -- and nothing would tell. So the first time
 * the name is asked for it is tried, and a zone that came out as GMT without being asked for by that name is said in the
 * log. (TimeZone.getTimeZone is called from inside getDefaultRef here; both lock the class TimeZone, on the same thread.)
 */
static void give_timezone_getter(void)
{
    mg_jvalue arg;
    arg.j = 0;
    arg.l = mg_dvm_new("megler/runtime/PhoneTimeZone", "()V", NULL);
    if (!arg.l || !mg_dvm_call_static("org/apache/harmony/luni/internal/util/TimezoneGetter", "setInstance", "(Lorg/apache/harmony/luni/internal/util/TimezoneGetter;)V", &arg, NULL)) {
        mg_warn("java: libcore was not given the phone's time zone (%s); an app's times are GMT", mg_dvm_pending() ? mg_dvm_class_of(mg_dvm_pending())->name : "no getter");
        mg_dvm_clear_pending();
    }
}

N(PhoneTimeZone_getId)
{
    static char tried[64];
    const char *id = mg_timezone_id();
    mg_jvalue arg, zone, name;
    c->ret.l = NULL;
    if (!id[0]) return;
    c->ret.l = mg_dvm_new_string(id);
    if (!strcmp(tried, id)) return;
    mg_strlcpy(tried, id, sizeof(tried));
    arg.j = zone.j = name.j = 0;
    arg.l = c->ret.l;
    if (mg_dvm_call_static("java/util/TimeZone", "getTimeZone", "(Ljava/lang/String;)Ljava/util/TimeZone;", &arg, &zone) && zone.l
        && mg_dvm_call_virtual(zone.l, "getID", "()Ljava/lang/String;", NULL, &name) && name.l) {
        const char *got = mg_dvm_string_utf8(name.l);
        if (got && !strcmp(got, "GMT") && strcmp(id, "GMT") != 0)
            mg_warn("java: the phone's time zone is given as \"%s\", which the Android root's tzdata does not have: an app's times are GMT", id);
        else mg_info("java: the time zone is %s", got ? got : id);
    }
    mg_dvm_clear_pending();
}

/* ------------------------------------------------------------------ DexFile */

/*
 * dalvik.system.DexFile is how libcore's class loaders reach the runtime: a
 * PathClassLoader opens each file of its path (openDexFileNative, which
 * hands back a "cookie") and asks for classes out of it by name
 * (defineClassNative). There is one class path here and no loading through a
 * loader, so opening a file means putting its classes on that path, if they
 * are not there, and a class asked of any cookie is the class of that name
 * wherever it was added. The files the app was started with are on the path
 * before the app's loader is made; mg_dvm_dex_source_added says which they
 * are, by the names the app knows them under: the base and each split with code (MG_APK_MAX_SPLITS, 96).
 */
#define MAX_SOURCES 104
static char *g_sources[MAX_SOURCES];
static volatile i32 g_nsources;

void mg_dvm_dex_source_added(const char *guest_path)
{
    MG_ART_ROUTE_VOID((void)guest_path);
    i32 slot = mg_atomic_add(&g_nsources, 1) - 1;
    if (slot < MAX_SOURCES) g_sources[slot] = mg_strdup(guest_path);
    else mg_atomic_add(&g_nsources, -1);
}

/*
 * An app's isolated feature splits (android:isolatedSplits), by the path the app knows each under and the host's file. Android
 * loads such a split with a class loader of its own (LoadedApk.getSplitClassLoader), its parent the loader of the split it
 * uses or the base's, and the base's loader has none of the split's classes. Chrome 158's browser is in its split "chrome":
 * its activities check that their class's loader is the application context's, which Chrome sets to the split's; on the
 * one class path every class of the split was the base loader's, and Chrome ended at its start with "ClassLoader mismatch
 * detected." Such a split is not put on the path (mg_java.c); a loader that opens it gets a child scope (child_scope_for).
 */
#define MAX_ISOLATED 32
static char *g_isolated_guest[MAX_ISOLATED], *g_isolated_host[MAX_ISOLATED];
static volatile i32 g_nisolated;
void mg_dvm_isolated_split(const char *guest_path, const char *host_path)
{
    i32 slot = mg_atomic_add(&g_nisolated, 1) - 1;
    if (slot >= MAX_ISOLATED) {
        mg_atomic_add(&g_nisolated, -1);
        return;
    }
    g_isolated_host[slot] = mg_strdup(host_path);
    g_isolated_guest[slot] = mg_strdup(guest_path);
}
/* Two host paths of one file, as Windows compares them: whatever the case, either slash. */
static bool same_host_path(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a == '\\' ? '/' : *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b == '\\' ? '/' : *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return false;
    }
    return !*a && !*b;
}
/* Whether a file a loader opens is an isolated split: by the app's path for it, or by the host's file (a link to it). */
static bool isolated_split(const char *source, const char *host)
{
    i32 i, n = g_nisolated;
    for (i = 0; i < n && i < MAX_ISOLATED; i++)
        if ((g_isolated_guest[i] && !strcmp(g_isolated_guest[i], source)) || (host && g_isolated_host[i] && same_host_path(g_isolated_host[i], host))) return true;
    return false;
}

/*
 * A service scope's files besides its APK. The code of a scope sees the platform's classes and its own scope's, never the
 * app's path (mg_dvm_class.c, definition), so a file that code opens joins its scope, once: one opened for the scope's own
 * loader (BaseDexClassLoader.addDexPath, a DexFile made for it), and, in a scope that is another of the app's own processes
 * (megler.Processes), one opened for no loader at all, as the app's own process's joins the app's path. Facebook Lite keeps
 * all but its shell in DEX files it unpacks into its data folder and opens with DexFile.loadDex(path, out, 0) in every one of
 * its processes; its push process ":fbns" found them on the app's path already ("there", below), had none of their classes
 * in its scope, and neither its Application's delegate (com.facebook.lite.LeanClientApplication) nor its service
 * (com.facebook.rti.push.service.FbnsService) was found (packages 696, 699).
 */
#define MAX_SCOPE_SOURCES 128
static struct {
    int scope;
    char *source;
} g_scope_sources[MAX_SCOPE_SOURCES];
static int g_nscope_sources;
static mg_lock g_scope_sources_lock = MG_LOCK_INIT;

/*
 * The bytes of a DEX file read before, when the file at this path is that one: of its size, with its header's checksum and
 * SHA-1 (bytes 8 to 32). A second scope shares them, as scopes share an APK's DEX files (mg_dvm_apk.c): Facebook Lite's
 * larger one is 10 MB, and each of its processes would hold a copy.
 */
static const u8 *dex_read_before(const char *host, size_t *size)
{
    u8 head[32];
    mg_stat st;
    mg_file *f;
    const u8 *found = NULL;
    u32 i, n;
    int err = 0;
    bool read;
    if (!(f = mg_file_open(host, MG_O_READ, &err))) return NULL;
    read = mg_file_stat(f, &st) && st.size >= 0x70 && mg_file_pread(f, head, sizeof(head), 0, &err) == (i64)sizeof(head);
    mg_file_close(f);
    if (!read) return NULL;
    mg_dvm_lock();
    for (i = 0, n = mg_dvm_dex_count(); i < n && !found; i++) {
        mg_dvm_dex *d = mg_dvm_dex_at(i);
        /* (Not one viewed without its code, mg_dvm_dex.c: its bytes are not all there.) */
        if (d && d->b && !d->lazy && !d->boot && !d->hole_hi && d->size == st.size && !memcmp(d->b, head, sizeof(head))) found = d->b;
    }
    mg_dvm_unlock();
    if (found) *size = (size_t)st.size;
    return found;
}

/* Whether the file's classes are in the scope: put there now, or before. */
static bool scope_source_add(int scope, const char *source)
{
    char *host;
    size_t n = strlen(source);
    bool there = false, shared = false;
    int i;
    mg_lock_acquire(&g_scope_sources_lock);
    for (i = 0; i < g_nscope_sources && !there; i++) there = g_scope_sources[i].scope == scope && !strcmp(g_scope_sources[i].source, source);
    if (!there && (host = mg_fs_host_path(source)) != NULL) {
        if (n > 4 && !strcmp(source + n - 4, ".dex")) {
            const char *slash = strrchr(source, '/');
            size_t size = 0;
            u8 *read = NULL;
            const u8 *data = dex_read_before(host, &size);
            shared = data != NULL;
            if (!data) data = read = mg_file_read_all(host, &size);
            there = data && mg_dvm_add_dex_scope(data, size, slash ? slash + 1 : source, scope);
            if (!there) free(read);
        } else {
            there = mg_dvm_add_apk_scope(host, scope) > 0;
        }
        free(host);
        if (there) {
            if (g_nscope_sources < MAX_SCOPE_SOURCES) {
                g_scope_sources[g_nscope_sources].scope = scope;
                g_scope_sources[g_nscope_sources].source = mg_strdup(source);
                g_nscope_sources++;
            }
            mg_info("dvm: %s: opened by the code of scope %d, whose classes its own are from now on%s", source, scope,
                    shared ? " (its bytes are the ones read before, shared)" : "");
        }
    }
    mg_lock_release(&g_scope_sources_lock);
    return there;
}

/*
 * The scope of another of the app's own processes whose code is opening a file: that of the innermost frame of an app's code
 * or a service's, when it is a service scope over an APK the app itself runs from. 0 for the app's own process, and for a
 * service hosted here (Google Play services, the WebView), whose files opened for no loader go where they always did.
 */
static int opening_process_scope(void)
{
    mg_dvm_frame *f;
    for (f = mg_dvm_self()->top; f; f = f->prev) {
        mg_dvm_class *k = f->m ? f->m->cls : NULL;
        i32 i, known = g_nsources;
        if (!k || (k->scope <= 0 && !mg_dvm_class_is_app(k))) continue;
        if (k->scope <= 0 || k->scope >= SERVICE_SCOPES || !g_service_apks[k->scope]) return 0;
        for (i = 0; i < known && i < MAX_SOURCES; i++)
            if (g_sources[i] && !strcmp(g_sources[i], g_service_apks[k->scope])) return k->scope;
        return 0;
    }
    return 0;
}

/*
 * The runtime's DEX files of `source` (a guest path), into `out`: those added since `first` where any were, else those
 * registered under its file's name -- "<name>!classes<N>.dex" of an APK (mg_dvm_add_apk_scope), "<name>" of a DEX file --
 * in the scope of the first of them, in their order. How many.
 */
static u32 source_dexes(const char *source, u32 first, u32 *out, u32 cap)
{
    u32 n = 0, i, count = mg_dvm_dex_count();
    char *host;
    const char *name, *slash, *back;
    size_t len;
    int scope = -1;
    if (count > first) {
        for (i = first; i < count && n < cap; i++) out[n++] = i;
        return n;
    }
    host = mg_fs_host_path(source);
    if (!host) return 0;
    slash = strrchr(host, '/');
    back = strrchr(host, '\\');
    name = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : host;
    len = strlen(name) < 60 ? strlen(name) : 60;
    for (i = 0; i < count && n < cap; i++) {
        mg_dvm_dex *d = mg_dvm_dex_at(i);
        if (!d || strncmp(d->name, name, len) || (d->name[len] != '!' && d->name[len]) || (scope >= 0 && d->scope != scope)) continue;
        scope = d->scope;
        out[n++] = i;
    }
    free(host);
    return n;
}

/*
 * A .dex file the app opens by its path, opened as ART 9 opens it (DexFileLoader::OpenDexFile, then OpenCommon): its bytes
 * through libart.so's art::DexFileLoader::OpenCommon, named by its path, its location checksum its header's, and the bytes
 * of the art::DexFile that hands back are what the runtime loads (dvm/mg_dvm_artdex.c, mg_dvm_art_open).
 */
static bool dex_file_through_art(const char *host, const char *source)
{
    size_t size = 0, n = 0;
    u8 *data = mg_file_read_all(host, &size);
    const char *slash = strrchr(source, '/');
    const u8 *b;
    void *art;
    u32 index;
    bool added;
    if (!data || size < 0x70) {
        free(data);
        return false;
    }
    art = mg_dvm_art_open(data, size, source, mg_dvm_rd32(data + 8));
    b = mg_dvm_art_dexfile_bytes(art, &n);
    if (!b) {
        free(data);
        return false;
    }
    mg_dvm_lock();
    index = mg_dvm_dex_count();
    added = mg_dvm_add_dex(b, n, slash ? slash + 1 : source);
    mg_dvm_unlock();
    if (added) mg_dvm_dex_set_art(index, art);
    return added;
}

N(DexFile_openDexFileNative)
{
    const char *source = mg_dvm_string_utf8(c->args[0].l);
    mg_jobj *cookie;
    mg_dvm_class *lk = c->args[3].l ? mg_dvm_class_of(c->args[3].l) : NULL;
    char *host;
    size_t n;
    i32 i, known = g_nsources;
    int own = 0;
    bool there = false;
    u32 first = mg_dvm_dex_count();
    mg_dvm_cookie_fields_known();
    if (!source) {
        mg_dvm_throw("java/lang/NullPointerException", "sourceName == null");
        return;
    }
    /*
     * A service's scope before all else, the app's own APK being one's too (another of its processes): a service loader's
     * path list opening its APK, in its constructor, makes the scope (service_scope_open); what else is opened for that
     * loader, or by the code of another of the app's processes for no loader (or the boot class path's, which says as little),
     * joins the scope (above).
     */
    if (lk && !strcmp(lk->name, "megler/ServiceClassLoader")) {
        own = mg_dvm_loader_scope(c->args[3].l);
        if (!own) {
            if (!service_scope_open(c->args[3].l, source)) return;
            there = true;
        }
    } else if (!lk || !strcmp(lk->name, "java/lang/BootClassLoader")) {
        own = opening_process_scope();
    }
    if (own > 0 && own < SERVICE_SCOPES) {
        if (!(g_service_apks[own] && !strcmp(g_service_apks[own], source)) && !scope_source_add(own, source)) {
            mg_dvm_throw("java/io/IOException", "No original dex files found for dex location %s", source);
            return;
        }
        there = true;
    }
    for (i = 0; i < known && !there; i++) there = !strcmp(g_sources[i], source);
    /* openDexFileNative(sourceName, outputName, flags, loader, elements): a loader other than the app's over a service's APK
       is that service's scope under another name, and the APK's classes stay off the app's path. */
    if (!there && c->args[3].l && c->args[3].l != g_dvm.app_loader && service_apk_scope(source)) {
        if (!alias_loader(c->args[3].l, service_apk_scope(source), source)) {
            mg_dvm_throw("java/io/IOException", "too many class loaders over service APKs (%s)", source);
            return;
        }
        there = true;
    }
    /* A loader of a module's, a DelegateLastClassLoader, or an isolated split's: a scope of its own (above). */
    if (!there && c->args[3].l && c->args[3].l != g_dvm.app_loader) {
        bool made, split;
        int child;
        host = mg_fs_host_path(source);
        split = isolated_split(source, host);
        free(host);
        child = child_scope_for(c->args[3].l, split, &made);
        if (child > 0) {
            host = mg_fs_host_path(source);
            n = strlen(source);
            if (host && n > 4 && !strcmp(source + n - 4, ".dex")) {
                size_t size = 0;
                u8 *data = mg_file_read_all(host, &size);
                const char *slash = strrchr(source, '/');
                there = data && mg_dvm_add_dex_scope(data, size, slash ? slash + 1 : source, child);
                if (!there) free(data);
            } else if (host && (there = mg_dvm_add_apk_scope(host, child) > 0)) {
                /* its native libraries are its APK's (Google Play services' Cronet module: lib/armeabi-v7a/libcronet.<version>.so,
                   stored, which it loads by the path "<apk>!/lib/armeabi-v7a/..."); before, the one of Play Store's own Cronet
                   was taken, and the module stopped on its version. An isolated split's and a plug-in's are the app's already. */
                if (mg_dvm_library_scope(child) == child) mg_ld_add_service_apk(host, child);
            }
            free(host);
            if (!there) {
                if (made) child_scope_release(child);
                mg_dvm_throw("java/io/IOException", "No original dex files found for dex location %s", source);
                return;
            }
            if (made) {
                int parent;
                bool own_first;
                mg_dvm_scope_child(child, &parent, &own_first);
                mg_info("dvm: a %s over %s: %sscope %d of its own, its %s first, then scope %d", mg_dvm_class_of(c->args[3].l)->name, source,
                        split ? "an isolated split's, " : "", child, own_first ? "own files" : "parent's", parent);
            }
        }
    }
    if (!there) {
        /* A file the app names itself (a second DEX file it unpacked, a plug-in): its classes join the path, after everything there. */
        u32 before = mg_dvm_dex_count(), j;
        host = mg_fs_host_path(source);
        n = strlen(source);
        if (host && n > 4 && !strcmp(source + n - 4, ".dex")) there = dex_file_through_art(host, source);
        else if (host) there = mg_dvm_add_apk(host) > 0;
        free(host);
        if (!there) {
            mg_dvm_throw("java/io/IOException", "No original dex files found for dex location %s", source);
            return;
        }
        mg_dvm_dex_source_added(source);
        /* DexFile opened these classes for this loader. Class.getClassLoader (and its
           resource and native-library lookup) must point back to that loader. */
        for (j = before; j < mg_dvm_dex_count(); j++) {
            mg_dvm_dex *d = mg_dvm_dex_at(j);
            if (d && d->scope == 0) d->loader = c->args[3].l;
        }
    }
    /* The cookie as ART's: no oat file, then the file's DEX files, each an art::DexFile once an app's code reads it (mg_dvm_artdex.c). */
    {
        u32 index[64], k = source_dexes(source, first, index, 64);
        cookie = mg_dvm_cookie_new(index, k);
    }
    c->ret.l = cookie;
}

/*
 * A DEX file handed over in memory: dalvik.system.InMemoryDexClassLoader (Android 8 and later), which is how a library
 * that carries Java code inside its native one puts it on the path -- JUCE does, and comScore in MX Player is built with
 * it; Facebook's Audience Network loads its own DEX so. Its bytes are copied (the runtime keeps a DEX's bytes for good,
 * and the buffer is the app's), and its classes join the one path like a file's that the app opens.
 */
static void in_memory_dex(mg_jcall *c, const u8 *bytes, i64 limit, i32 start, i32 end)
{
    static volatile i32 count;
    char label[48];
    mg_jobj *cookie;
    u8 *copy;
    size_t n;
    u32 index;
    bool added;
    if (!bytes || start < 0 || end <= start || end > limit) {
        mg_dvm_throw("java/io/IOException", "no DEX file in the buffer given (%d to %d)", (int)start, (int)end);
        return;
    }
    n = (size_t)(end - start);
    copy = (u8 *)mg_alloc(n);
    memcpy(copy, bytes + start, n);
    int number = (int)mg_atomic_add(&count, 1);
    snprintf(label, sizeof(label), "in-memory DEX %d", number);
    if (mg_flag("dump-memory-dex")) {
        char *path = mg_sprintf("%s/memory-%d.dex", megler_data_dir(), number);
        if (mg_file_write_all(path, copy, n)) mg_info("dvm: diagnostic DEX saved as memory-%d.dex", number);
        free(path);
    }
    /*
     * Opened as ART 9 opens it (DexFile_createCookieWithDirectBuffer, CreateDexFile): through libart.so's
     * art::DexFileLoader::OpenCommon, its location "Anonymous-DexFile@<begin>-<end>", its location checksum 0 -- so that a
     * hook there sees it, and the bytes the art::DexFile it hands back holds (its own, where it gave others) are what the
     * runtime loads (dvm/mg_dvm_artdex.c, mg_dvm_art_open). No lock of the runtime's is held: the hook is the app's code.
     */
    {
        char location[64];
        const u8 *opened;
        size_t opened_size = 0;
        void *art;
        snprintf(location, sizeof(location), "Anonymous-DexFile@%p-%p", (void *)copy, (void *)(copy + n));
        art = mg_dvm_art_open(copy, n, location, 0);
        opened = mg_dvm_art_dexfile_bytes(art, &opened_size);
        if (!art || !opened) {
            free(copy);
            mg_dvm_throw("java/io/IOException", "Failed to open dex files from memory: no DEX file came of %s (%u bytes)", label, (unsigned)n);
            return;
        }
        mg_dvm_lock();
        index = mg_dvm_dex_count();
        added = mg_dvm_add_dex(opened, opened_size, label);
        mg_dvm_unlock();
        if (added) mg_dvm_dex_set_art(index, art);
        if (added && opened != copy) mg_info("dvm: %s: its bytes as libart.so's OpenCommon handed them back, not the buffer's (%u bytes)", label,
                                             (unsigned)opened_size);
    }
    if (!added) {
        mg_dvm_throw("java/io/IOException", "the buffer is not a DEX file this runtime can read (%s, %u bytes)", label, (unsigned)n);
        return;
    }
    /* The cookie as ART's, its one DEX file this one (mg_dvm_artdex.c): defineClassNative knows the in-memory file by it, and
       its parent must not define the child's memory classes. */
    cookie = mg_dvm_cookie_new(&index, 1);
    c->ret.l = cookie;
}

/* createCookieWithArray(byte[] buf, int start, int end) */
N(DexFile_createCookieWithArray)
{
    mg_jobj *a = c->args[0].l;
    if (!a) {
        mg_dvm_throw("java/lang/NullPointerException", "buf == null");
        return;
    }
    in_memory_dex(c, (const u8 *)a->u.arr.data, a->u.arr.len, c->args[1].i, c->args[2].i);
}

/* createCookieWithDirectBuffer(ByteBuffer buf, int start, int end): a direct buffer, whose memory is at its address field. */
N(DexFile_createCookieWithDirectBuffer)
{
    mg_jvalue address, capacity;
    address.j = capacity.j = 0;
    if (!c->args[0].l || !mg_dvm_get_field(c->args[0].l, "address", &address) || !mg_dvm_get_field(c->args[0].l, "capacity", &capacity)) {
        mg_dvm_throw("java/io/IOException", "a ByteBuffer that is not a direct one");
        return;
    }
    in_memory_dex(c, (const u8 *)(mg_addr)address.j, capacity.i, c->args[1].i, c->args[2].i);
}

N(DexFile_defineClassNative)
{
    const char *name = mg_dvm_string_utf8(c->args[0].l);
    char internal[400];
    mg_dvm_class *k;
    mg_dvm_dex *memory = NULL;
    mg_jobj *cookie = c->args[2].l;
    size_t i;
    int scope = mg_dvm_loader_scope(c->args[1].l); /* defineClassNative(name, loader, cookie, dexFile) */
    if (!name || strlen(name) >= sizeof(internal)) return;
    if (cookie && cookie->kind == MG_J_PRIM_ARRAY && cookie->u.arr.etype == 'J' && cookie->u.arr.len == 2) {
        memory = mg_dvm_cookie_dex(cookie, 1);
        if (memory && !strncmp(memory->name, "in-memory DEX ", 14)) {
            if (memory->loader && memory->loader != c->args[1].l) return;
            memory->loader = c->args[1].l;
        } else {
            memory = NULL;
        }
    }
    for (i = 0; name[i]; i++) internal[i] = name[i] == '.' ? '/' : name[i];
    internal[i] = 0;
    /* A class that is not there is null and no exception: the loader goes on to its next file, and throws ClassNotFoundException itself. */
    if (!mg_dvm_class_exists_scope(internal, scope)) return;
    k = mg_dvm_find_class_scope(internal, scope);
    if (k && k->dex && !strncmp(k->dex->name, "in-memory DEX ", 14) && k->dex != memory) return;
    if (memory && (!k || k->dex != memory)) return;
    /* A child scope's loader defines its own classes alone: its parent's, its loadClass asks the parent for. */
    if (k && scope >= SERVICE_SCOPES && k->scope != scope) return;
    c->ret.l = k ? mg_dvm_mirror(k) : NULL;
}

/*
 * VMClassLoader.findLoadedClass(loader, name). There is one class path, which ClassLoader.loadClass reaches through its parent,
 * so for a loader of that path the answer is null, as it always was. A loader of a scope of its own (another name of a
 * service's) has all the classes of its scope at once, the platform's among them: ART too finds a class of a loader's own DEX
 * files here, without asking the parent. The parent here would be the client's path, where a class of the same name may be
 * the client's.
 */
N(VMClassLoader_findLoadedClass)
{
    const char *given = c->args[1].l ? mg_dvm_string_utf8(c->args[1].l) : NULL;
    int scope = mg_dvm_loader_scope(c->args[0].l);
    char internal[400];
    mg_dvm_class *k;
    size_t i;
    if (!scope || !given || strlen(given) >= sizeof(internal) || strchr(given, '/')) return;
    for (i = 0; given[i]; i++) internal[i] = given[i] == '.' ? '/' : given[i];
    internal[i] = 0;
    if (!mg_dvm_class_exists_scope(internal, scope)) return;
    k = mg_dvm_find_class_scope(internal, scope);
    c->ret.l = k ? mg_dvm_mirror(k) : NULL;
}

/* getClassNameList(cookie): the classes of the app's own files (the cookie does not say which file; they are one path). */
N(DexFile_getClassNameList)
{
    u32 total = mg_dvm_defined_count(), i, n = 0;
    mg_jobj *out;
    for (i = 0; i < total; i++) {
        mg_dvm_dex *d = NULL;
        mg_dvm_defined_name(i, &d);
        if (d && d->app) n++;
    }
    out = mg_dvm_new_array("[Ljava/lang/String;", (i32)n);
    for (i = 0, n = 0; out && i < total; i++) {
        mg_dvm_dex *d = NULL;
        const char *name = mg_dvm_defined_name(i, &d);
        if (d && d->app) out->u.oarr.v[n++] = dotted(name);
    }
    c->ret.l = out;
}

N(DexFile_true) { c->ret.z = 1; }

N(VMRuntime_bootClassPath)
{
    char jars[8][64], text[600];
    size_t k = 0;
    int n = boot_jars(jars, 8), i;
    text[0] = 0;
    for (i = 0; i < n; i++) k += (size_t)snprintf(text + k, sizeof(text) - k, "%s%s", i ? ":" : "", jars[i]);
    c->ret.l = mg_dvm_new_string(text);
}

N(VMClassLoader_getBootClassPathEntries)
{
    char jars[8][64];
    int n = boot_jars(jars, 8), i;
    mg_jobj *a = mg_dvm_new_array("[Ljava/lang/String;", n);
    for (i = 0; a && i < n; i++) a->u.oarr.v[i] = mg_dvm_new_string(jars[i]);
    c->ret.l = a;
}

N(VMRuntime_classPath) { c->ret.l = mg_dvm_new_string("."); }
N(VMRuntime_vmVersion) { c->ret.l = mg_dvm_new_string("2.1.0"); }
N(VMRuntime_vmLibrary) { c->ret.l = mg_dvm_new_string("libart.so"); }
N(VMRuntime_instructionSet) { c->ret.l = mg_dvm_new_string("arm"); }
/*
 * The runtime's command line, -D properties libcore applies after its own (System.initUnchangeableSystemProperties): user.locale,
 * the phone's language and region, which Locale.getDefault() is made of first (mg_locale_tag). Here and not in the special
 * properties, which are libopenjdk.so's where it runs.
 */
N(VMRuntime_properties)
{
    char locale[64];
    bool arm64 = mg_arm64_translation_available();
    mg_jobj *a = mg_dvm_new_array("[Ljava/lang/String;", arm64 ? 2 : 1);
    snprintf(locale, sizeof(locale), "user.locale=%s", mg_locale_tag());
    if (a) {
        a->u.oarr.v[0] = mg_dvm_new_string(locale);
        if (arm64) a->u.oarr.v[1] = mg_dvm_new_string("megler.arm64Translation=true");
    }
    c->ret.l = a;
}
N(VMRuntime_getTargetHeapUtilization) { c->ret.f = 0.75f; }

/*
 * newNonMovableArray and newUnpaddedArray: an array of the class's elements, none padded. A non-movable one is fixed: the
 * collector's compaction never moves it (DirectByteBuffer's memory is one, its address taken with addressOf).
 */
N(VMRuntime_newArray)
{
    mg_dvm_class *e = c->args[0].l ? mg_dvm_mirror_class(c->args[0].l) : NULL;
    mg_dvm_class *a;
    char *name;
    if (!e) {
        npe("componentType == null");
        return;
    }
    name = e->prim ? mg_sprintf("[%c", e->prim) : e->name[0] == '[' ? mg_sprintf("[%s", e->name) : mg_sprintf("[L%s;", e->name);
    a = mg_dvm_find_class_scope(name, e->scope);
    free(name);
    if (a) c->ret.l = mg_dvm_alloc_array(a, c->args[1].i);
}
N(VMRuntime_newNonMovableArray)
{
    c->ret.l = NULL;
    VMRuntime_newArray(c);
    mg_dvm_obj_fix(c->ret.l);
}

/* The elements' address, which Java keeps as a number (MemoryRef, Buffer.address): the array never moves from now on. */
N(VMRuntime_addressOf)
{
    mg_jobj *a = c->args[0].l;
    if (!a || a->kind != MG_J_PRIM_ARRAY) {
        mg_dvm_throw("java/lang/IllegalArgumentException", "not a primitive array");
    } else {
        mg_dvm_obj_fix(a);
        c->ret.j = (i64)(mg_addr)a->u.arr.data;
    }
}

/* A native method that is about something this runtime does not have -- a collector, a JIT, a debugger, a zygote: nothing, and zero. */
N(nothing) { (void)c; }

/* -------------------------------------------------------------------- Class */

N(Class_getNameNative)
{
    mg_dvm_class *k = mg_dvm_mirror_class(c->self);
    c->ret.l = mg_dvm_intern_string(dotted(k->name));
}

N(Class_getPrimitiveClass)
{
    const char *name = mg_dvm_string_utf8(c->args[0].l);
    mg_dvm_class *k = name && mg_dvm_class_exists(name) && !strchr(name, '/') ? mg_dvm_find_class(name) : NULL;
    if (k && k->prim) c->ret.l = mg_dvm_mirror(k);
    else if (!mg_dvm_pending()) mg_dvm_throw("java/lang/ClassNotFoundException", "%s", name ? name : "null");
}

/* classForName: service loaders have their own namespace; existing loaders retain the app path. */
/*
 * A loader whose class is the app's own or a service's -- a subclass of ClassLoader that is not the platform's: Class.forName
 * asks it, with loadClass, as Android asks every loader. Chromium's WebView answers WebView.getWebViewClassLoader with a loader
 * of its own (WV.lP) over its scope's; looked for in the app's scope instead, androidx.webkit's way to the WebView's
 * support-library glue found nothing, the app had none of the WebView's features, and Yandex Maps' profile screen ended in
 * WebSettingsCompat.setAlgorithmicDarkeningAllowed with an UnsupportedOperationException (package 508).
 */
static bool asked_loader(mg_jobj *loader)
{
    mg_dvm_class *k;
    if (!loader || loader == g_dvm.app_loader) return false;
    k = mg_dvm_class_of(loader);
    return k && (k->scope > 0 || mg_dvm_class_is_app(k));
}

N(Class_classForName)
{
    const char *given = mg_dvm_string_utf8(c->args[0].l);
    mg_dvm_class *k;
    int scope = mg_dvm_loader_scope(c->args[2].l);
    char *name, *p;
    if (!given) {
        npe("name == null");
        return;
    }
    if (scope || asked_loader(c->args[2].l)) {
        mg_jvalue out = {0}, args[2] = {{0}, {0}};
        args[0].l = c->args[0].l;
        if (mg_dvm_call_virtual(c->args[2].l, "loadClass", "(Ljava/lang/String;Z)Ljava/lang/Class;", args, &out)) {
            k = mg_dvm_mirror_class(out.l);
            if (k && (!c->args[1].z || mg_dvm_ensure_init(k))) c->ret.l = out.l;
        }
        return;
    }
    name = mg_strdup(given);
    for (p = name; *p; p++)
        if (*p == '.') *p = '/';
    /* A name with a slash in it is not a Java name, and a primitive's name is not a class to be looked up. */
    if (strchr(given, '/') || !mg_dvm_class_exists_scope(name, scope) || (name[0] != '[' && !strchr(name, '/') && mg_dvm_find_class_scope(name, scope) && mg_dvm_find_class_scope(name, scope)->prim)) {
        mg_dvm_clear_pending();
        mg_dvm_throw("java/lang/ClassNotFoundException", "%s", given);
    } else {
        k = mg_dvm_find_class_scope(name, scope);
        if (k && k->dex && !strncmp(k->dex->name, "in-memory DEX ", 14) &&
            (!c->args[2].l || k->dex->loader != c->args[2].l)) {
            /* BootClassLoader.findClass uses classForName with a null loader.
               A parent's lookup must fall through to the memory file's loader. */
            mg_dvm_throw("java/lang/ClassNotFoundException", "%s", given);
            free(name);
            return;
        }
        if (!k) {
            /* Named and not to be had: ClassNotFoundException, with what stopped it as the cause Java code looks for. */
            mg_jvalue a[2];
            mg_jobj *e;
            a[0].j = a[1].j = 0;
            a[1].l = mg_dvm_pending();
            mg_dvm_clear_pending();
            a[0].l = mg_dvm_new_string(given);
            e = mg_dvm_new("java/lang/ClassNotFoundException", "(Ljava/lang/String;Ljava/lang/Throwable;)V", a);
            if (e) mg_dvm_throw_object(e);
        } else if (!c->args[1].z || mg_dvm_ensure_init(k)) {
            c->ret.l = mg_dvm_mirror(k);
        }
    }
    free(name);
}

N(Class_getInterfacesInternal)
{
    mg_dvm_class *k = mg_dvm_mirror_class(c->self);
    mg_jobj *a;
    int i;
    if (!k->nifaces) return;                                     /* null for none: the caller makes the empty array */
    a = mg_dvm_new_array("[Ljava/lang/Class;", k->nifaces);
    for (i = 0; a && i < k->nifaces; i++) a->u.oarr.v[i] = mg_dvm_mirror(k->ifaces[i]);
    c->ret.l = a;
}

N(Class_newInstance)
{
    mg_dvm_class *k = mg_dvm_mirror_class(c->self);
    mg_dvm_method *ctor = mg_dvm_find_method(k, "<init>", "()V", false);
    mg_jobj *o;
    if (k->prim || k->name[0] == '[' || (k->flags & (DVM_ACC_INTERFACE | DVM_ACC_ABSTRACT)) || !ctor) {
        mg_dvm_throw("java/lang/InstantiationException", "%s%s", k->name, ctor ? "" : " has no zero argument constructor");
        return;
    }
    if (!mg_dvm_ensure_init(k)) return;
    o = mg_dvm_alloc_object(k);
    if (o && mg_dvm_invoke(ctor, o, NULL, NULL)) c->ret.l = o;
}

N(Class_getInnerClassFlags) { c->ret.i = c->args[0].i; }      /* what the class file itself says: the InnerClass annotation is not read */
N(Class_false) { c->ret.z = 0; }
N(Class_null) { c->ret.l = NULL; }

/*
 * Natives libcore declares and Android's own libraries do not have either: on Android they are an UnsatisfiedLinkError
 * for whoever reaches them. Two can be reached by ordinary code, and get the answer that is true here instead.
 * Runtime.runFinalization0: nothing is collected, so no finalizer waits. Package.getSystemPackage0 and
 * getSystemPackages0, which Package.getPackage and getPackages ask when the caller is a class of the boot class path:
 * no package of the system's is known by a file it came from.
 */
/* runFinalization: until the objects the last collections found to finalize have been finalized (mg_dvm_gc.c's reference thread). */
N(Runtime_runFinalization0)
{
    (void)c;
    mg_dvm_gc_run_finalization();
}
/* Runtime.gc(), which System.gc() calls: a collection, as ART does one. */
N(Runtime_gc)
{
    (void)c;
#ifdef MG_WP81
    /* Only the framework's own post-onLowMemory request is advisory.
       Ordinary calls (including those inside app callbacks) still wait. */
    mg_dvm_frame *caller = mg_dvm_self()->top;
    if (caller && caller->m && caller->m->cls && !strcmp(caller->m->cls->name, "java/lang/Runtime"))
        caller = caller->prev;
    if (caller && caller->m && caller->m->cls && !strcmp(caller->m->cls->name, "megler/AppRunner") &&
        !strcmp(caller->m->name, "memoryShort")) {
        mg_dvm_gc("phone trim", NULL);
        return;
    }
#endif
    mg_dvm_gc("System.gc", NULL);
}
/* Native memory a Java object keeps alive (NativeAllocationRegistry registers it so): it counts toward the next collection. */
N(VMRuntime_registerNativeAllocation) { mg_dvm_gc_native(c->args[0].i); }
N(VMRuntime_registerNativeFree) { mg_dvm_gc_native(-(i64)c->args[0].i); }

/*
 * UNIXProcess.forkAndExec, which is Runtime.exec and ProcessBuilder.start. An app's process cannot start another here,
 * and there is no /system/bin to start anything from: no sh, no getprop, no su. The answer is the one Android gives for a
 * program that is not on the phone, ENOENT, which libcore turns into "IOException: Cannot run program "getprop": error=2,
 * No such file or directory" -- what an app that probes for su already expects and catches. (libcore's own native would try
 * to fork, and say "error=38, Function not implemented", which no Android phone ever says.)
 */
N(UNIXProcess_forkAndExec)
{
#ifdef MG_WP81
    /* There is no Android log daemon on Phone. Give readers such as
     * BravePipe's startup log viewer an empty, finished stream. Never
     * start a child or expose host logs. -1 selects libcore's null streams. */
    mg_jobj *prog = c->args[0].l, *fds = c->args[6].l;
    if (prog && fds && prog->kind == MG_J_PRIM_ARRAY && fds->kind == MG_J_PRIM_ARRAY &&
        fds->u.arr.len == 3 && fds->u.arr.esz == sizeof(i32) &&
        ((prog->u.arr.len == sizeof("logcat") && !memcmp(prog->u.arr.data, "logcat", sizeof("logcat"))) ||
         (prog->u.arr.len == sizeof("/system/bin/logcat") &&
          !memcmp(prog->u.arr.data, "/system/bin/logcat", sizeof("/system/bin/logcat"))))) {
        memset(fds->u.arr.data, 0xff, 3 * sizeof(i32));
        c->ret.i = 0;
        return;
    }
#endif
    mg_dvm_throw("java/io/IOException", "error=2, No such file or directory");
    c->ret.i = -1;
}
/*
 * And UNIXProcess.initIDs, which its class's initialiser calls before the first exec: libcore's sets SIGCHLD to its default
 * with sigaction and throws InternalError ("Can't set SIGCHLD handler") when that fails. Facebook's sigmux hooks sigaction,
 * and through the hook the call failed: the class could not be initialised, and the Error, which nobody catches where an
 * IOException is expected, ended the app at its first Runtime.exec. No child is ever started here, so there is no SIGCHLD
 * to be ready for, nor a PATH to search: nothing to do, and the exec then fails as above.
 */
N(UNIXProcess_initIDs) { (void)c; }
#ifdef MG_WP81
N(UNIXProcess_waitForProcessExit) { c->ret.i = 0; }
N(UNIXProcess_destroyProcess) { (void)c; }
#endif
N(Package_getSystemPackages0) { c->ret.l = mg_dvm_new_array("[Ljava/lang/String;", 0); }

/* ---------------------------------------------------------------- the rest */

N(AtomicLong_VMSupportsCS8) { c->ret.z = 1; }

N(Reference_getReferent) { c->ret.l = get(c->self, "referent").l; }
N(Reference_clearReferent) { set_obj(c->self, "referent", NULL); }

N(Array_createObjectArray)
{
    mg_dvm_class *e = c->args[0].l ? mg_dvm_mirror_class(c->args[0].l) : NULL;
    mg_dvm_class *a;
    char *name;
    if (!e) {
        npe("componentType == null");
        return;
    }
    /* (The array class is the same every time: kept on the element's class after the first, mg_dvm_class.array_of.) */
    a = e->array_of;
    if (!a) {
        name = e->name[0] == '[' ? mg_sprintf("[%s", e->name) : mg_sprintf("[L%s;", e->name);
        a = mg_dvm_find_class_scope(name, e->scope);
        free(name);
        if (a) e->array_of = a;
    }
    if (a) c->ret.l = mg_dvm_alloc_array(a, c->args[1].i);
}

/* An array of `dims` dimensions, each element of each made: new int[2][3] by another road. */
static mg_jobj *multi_array(mg_dvm_class *array_class, const i32 *dims, i32 ndims)
{
    mg_jobj *a = mg_dvm_alloc_array(array_class, dims[0]);
    i32 i;
    if (!a || ndims == 1) return a;
    for (i = 0; i < dims[0]; i++) {
        a->u.oarr.v[i] = multi_array(array_class->component, dims + 1, ndims - 1);
        if (!a->u.oarr.v[i]) return NULL;
    }
    return a;
}

N(Array_createMultiArray)
{
    mg_dvm_class *e = c->args[0].l ? mg_dvm_mirror_class(c->args[0].l) : NULL;
    mg_jobj *dims = c->args[1].l;
    mg_dvm_class *a;
    char name[600];
    size_t k = 0;
    u32 i;
    if (!e || !dims || !dims->u.arr.len || dims->u.arr.len > 255) {
        mg_dvm_throw("java/lang/IllegalArgumentException", "Bad number of dimensions");
        return;
    }
    for (i = 0; i < dims->u.arr.len; i++) {
        if (((i32 *)dims->u.arr.data)[i] < 0) {
            mg_dvm_throw("java/lang/NegativeArraySizeException", "Dimension %u: %d", (unsigned)i, (int)((i32 *)dims->u.arr.data)[i]);
            return;
        }
        name[k++] = '[';
    }
    if (e->prim) snprintf(name + k, sizeof(name) - k, "%c", e->prim);
    else if (e->name[0] == '[') snprintf(name + k, sizeof(name) - k, "%s", e->name);
    else snprintf(name + k, sizeof(name) - k, "L%s;", e->name);
    a = mg_dvm_find_class_scope(name, e->scope);
    if (a) c->ret.l = multi_array(a, (const i32 *)dims->u.arr.data, (i32)dims->u.arr.len);
}

/* ------------------------------------------------------------------- Unsafe
 *
 * Fields by offset. An offset is counted in bytes from the object itself: an
 * instance field's is its slot's place after the header (what
 * java.lang.reflect.Field.getOffset says, mg_dvm_art_reflect.c), an array
 * element's is the header and then elements of the array's own size. A null
 * object means the offset is an address.
 */
static void *at(mg_jobj *o, i64 offset) { return o ? (void *)((u8 *)o + (size_t)offset) : (void *)(mg_addr)offset; }

#define UNSAFE_GET(Name, type, member)                                                      \
    N(Unsafe_get##Name) { c->ret.member = *(type *)at(c->args[0].l, c->args[1].j); }        \
    N(Unsafe_put##Name) { *(type *)at(c->args[0].l, c->args[1].j) = c->args[2].member; }    \
    N(Unsafe_get##Name##At) { c->ret.member = *(type *)(mg_addr)c->args[0].j; }             \
    N(Unsafe_put##Name##At) { *(type *)(mg_addr)c->args[0].j = c->args[1].member; }
UNSAFE_GET(Boolean, u8, z)
UNSAFE_GET(Byte, i8, b)
UNSAFE_GET(Char, u16, c)
UNSAFE_GET(Short, i16, s)
UNSAFE_GET(Int, i32, i)
UNSAFE_GET(Float, float, f)
UNSAFE_GET(Double, double, d)

/* 64 bits are read and written whole, also where the processor moves them as two halves: by the instruction pair that compares and swaps. */
static i64 load64(volatile i64 *p)
{
    i64 seen = *p;
    for (;;) {
        i64 now = mg_atomic_cas64(p, seen, seen);
        if (now == seen) return seen;
        seen = now;
    }
}

static void store64(volatile i64 *p, i64 v)
{
    i64 seen = *p;
    for (;;) {
        i64 now = mg_atomic_cas64(p, seen, v);
        if (now == seen) return;
        seen = now;
    }
}

N(Unsafe_getLong) { c->ret.j = load64((volatile i64 *)at(c->args[0].l, c->args[1].j)); }
N(Unsafe_putLong) { store64((volatile i64 *)at(c->args[0].l, c->args[1].j), c->args[2].j); }
N(Unsafe_getLongAt) { memcpy(&c->ret.j, (void *)(mg_addr)c->args[0].j, 8); }
N(Unsafe_putLongAt) { memcpy((void *)(mg_addr)c->args[0].j, &c->args[1].j, 8); }
N(Unsafe_getObject) { c->ret.l = *(mg_jobj **)at(c->args[0].l, c->args[1].j); }
N(Unsafe_putObject) { *(mg_jobj **)at(c->args[0].l, c->args[1].j) = c->args[2].l; }

N(Unsafe_compareAndSwapInt) { c->ret.z = mg_atomic_cas((volatile i32 *)at(c->args[0].l, c->args[1].j), c->args[2].i, c->args[3].i) == c->args[2].i; }
N(Unsafe_compareAndSwapLong) { c->ret.z = mg_atomic_cas64((volatile i64 *)at(c->args[0].l, c->args[1].j), c->args[2].j, c->args[3].j) == c->args[2].j; }
N(Unsafe_compareAndSwapObject)
{
    c->ret.z = mg_atomic_cas_ptr((void *volatile *)at(c->args[0].l, c->args[1].j), c->args[2].l, c->args[3].l) == (void *)c->args[2].l;
}

N(Unsafe_arrayBaseOffset) { c->ret.i = (i32)MG_DVM_HEADER; }
N(Unsafe_arrayIndexScale)
{
    mg_dvm_class *e = c->args[0].l ? mg_dvm_mirror_class(c->args[0].l) : NULL;
    switch (e ? e->prim : 0) {
    case 'Z': case 'B': c->ret.i = 1; break;
    case 'C': case 'S': c->ret.i = 2; break;
    case 'I': case 'F': c->ret.i = 4; break;
    case 'J': case 'D': c->ret.i = 8; break;
    default: c->ret.i = (i32)sizeof(mg_jobj *); break;
    }
}
N(Unsafe_addressSize) { c->ret.i = (i32)sizeof(void *); }
N(Unsafe_pageSize) { c->ret.i = 4096; }
N(Unsafe_allocateMemory)
{
    void *p = c->args[0].j > 0 && c->args[0].j < 0x7FFF0000 ? malloc((size_t)c->args[0].j) : NULL;
    if (!p && c->args[0].j) mg_dvm_throw("java/lang/OutOfMemoryError", "%lld bytes outside the heap", (long long)c->args[0].j);
    c->ret.j = (i64)(mg_addr)p;
}
N(Unsafe_freeMemory) { free((void *)(mg_addr)c->args[0].j); }
N(Unsafe_setMemory) { memset((void *)(mg_addr)c->args[0].j, c->args[2].b, (size_t)c->args[1].j); }
N(Unsafe_copyMemory) { memmove((void *)(mg_addr)c->args[1].j, (void *)(mg_addr)c->args[0].j, (size_t)c->args[2].j); }
/* copyMemoryToPrimitiveArray(long src, Object dst, long dstOffset, long bytes): the offset is into the array's elements. */
N(Unsafe_copyMemoryToArray) { memcpy((u8 *)c->args[1].l->u.arr.data + (size_t)c->args[2].j, (void *)(mg_addr)c->args[0].j, (size_t)c->args[3].j); }
N(Unsafe_copyMemoryFromArray) { memcpy((void *)(mg_addr)c->args[2].j, (const u8 *)c->args[0].l->u.arr.data + (size_t)c->args[1].j, (size_t)c->args[3].j); }
N(Unsafe_allocateInstance)
{
    mg_dvm_class *k = c->args[0].l ? mg_dvm_mirror_class(c->args[0].l) : NULL;
    if (k && mg_dvm_ensure_init(k)) c->ret.l = mg_dvm_alloc_object(k);
}

/* ------------------------------------------------------------------ the tables */

#define ARRAYCOPY(letter, name) { "java/lang/System", name, "([" letter "I[" letter "II)V", arraycopy_unchecked }
#define UNSAFE(Name, letter)                                                                        \
    { "sun/misc/Unsafe", "get" #Name, "(Ljava/lang/Object;J)" letter, Unsafe_get##Name },          \
    { "sun/misc/Unsafe", "put" #Name, "(Ljava/lang/Object;J" letter ")V", Unsafe_put##Name },      \
    { "sun/misc/Unsafe", "get" #Name, "(J)" letter, Unsafe_get##Name##At },                        \
    { "sun/misc/Unsafe", "put" #Name, "(J" letter ")V", Unsafe_put##Name##At }

/* Whole classes of methods that do nothing here: registered first, so that the table after it has the last word on any one of them. */
/*
 * What of k_art an app's process needs under ART as well (artvm/mg_artvm.c): libcore's own forkAndExec would try to
 * fork, and say "error=38, Function not implemented", which no Android phone says (UNIXProcess_forkAndExec above).
 */
/*
 * A scope loader under ART (megler.ServiceClassLoader, the flag art): its classes are its own already, ART's DexPathList
 * over the APK in a loader of its own, statics and all; what is the runtime's to do is the scope's number and its native
 * libraries, the linker's copies for that scope (mg_ld_add_service_apk; ART's library opening asks the scope of the loader:
 * artvm/mg_artvm.c, library_scope_enter). Android's optional Apache HTTP library goes on its path, as the dvm puts it in
 * every scope. The scope, or 0 with an exception thrown.
 */
N(ServiceClassLoader_openApk_art) {
    const char *path = mg_dvm_string_utf8(c->args[0].l);
    mg_jvalue a[1];
    char *host;
    int scope;
    if (!path) { npe("apk"); return; }
    mg_dvm_lock();
    for (scope = 1; scope < SERVICE_SCOPES && g_service_loaders[scope] && g_service_loaders[scope] != c->self; scope++);
    if (scope < SERVICE_SCOPES && g_service_loaders[scope] == c->self && g_service_apks[scope]) {
        mg_dvm_unlock();
        c->ret.i = scope;
        return;
    }
    if (scope < SERVICE_SCOPES) g_service_loaders[scope] = c->self;
    mg_dvm_unlock();
    if (scope == SERVICE_SCOPES) {
        mg_err("art: no class scope left for another service loader or process of the app's (%d in all): %s", SERVICE_SCOPES - 1, path);
        mg_dvm_throw("java/lang/IllegalStateException", "Too many service loaders");
        return;
    }
    host = mg_fs_host_path(path);
    if (!host || !mg_ld_add_service_apk(host, scope)) {
        free(host);
        mg_dvm_lock();
        g_service_loaders[scope] = NULL;
        mg_dvm_unlock();
        mg_dvm_throw("java/io/IOException", "Cannot load service APK %s", path);
        return;
    }
    free(host);
    g_service_apks[scope] = mg_strdup(path);
    mg_artvm_note_scope_loader(c->self, scope);
    a[0].l = mg_dvm_new_string("/system/framework/org.apache.http.legacy.dex");
    if (!mg_dvm_call_virtual(c->self, "addDexPath", "(Ljava/lang/String;)V", a, NULL)) mg_dvm_clear_pending();
    c->ret.i = scope;
}
/* The app's shared libraries (android.test.base) on a scope loader's path under ART, as its own loader has them: how many. */
N(ServiceClassLoader_addAppLibraries_art) {
    const char *libs = mg_artvm_app_libraries();
    char *list, *p, *next;
    int added = 0;
    if (!libs || !*libs) return;
    list = mg_strdup(libs);
    for (p = list; p && *p; p = next) {
        mg_jvalue a[1];
        next = strchr(p, ':');
        if (next) *next++ = 0;
        a[0].l = mg_dvm_new_string(p);
        if (mg_dvm_call_virtual(c->self, "addDexPath", "(Ljava/lang/String;)V", a, NULL)) added++;
        else mg_dvm_clear_pending();
    }
    free(list);
    c->ret.i = added;
}

/* Under ART: the process (its scope's root) of a loader or of one it is under; 0 for the app's own. */
int mg_dvm_art_scope_of_loader(mg_jobj *loader)
{
    mg_jvalue p;
    mg_jobj *l;
    int depth, s;
    for (l = loader, depth = 0; l && depth < 16; depth++) {
        if ((s = mg_dvm_loader_scope(l)) > 0) return mg_dvm_scope_root(s);
        p.l = NULL;
        if (!mg_dvm_call_virtual(l, "getParent", "()Ljava/lang/ClassLoader;", NULL, &p)) {
            mg_dvm_clear_pending();
            break;
        }
        l = p.l;
    }
    return 0;
}

/*
 * code_scope under ART: there are no frames of Megler's to read, so the innermost loader of an app's code or a service's on
 * the stack is ART's own VMStack.getClosestUserClassLoader, and the scope that of it or of a loader it is under.
 */
N(code_scope_art)
{
    mg_jvalue r;
    r.l = NULL;
    if (!mg_dvm_call_static("dalvik/system/VMStack", "getClosestUserClassLoader", "()Ljava/lang/ClassLoader;", NULL, &r)) {
        mg_dvm_clear_pending();
        r.l = NULL;
    }
    c->ret.i = mg_dvm_art_scope_of_loader(r.l);
}

/*
 * Runtime.nativeExit under ART, as JVM_Exit is on Megler's runtime (mg_dvm_jvm.c): code of one of the app's other processes
 * ends that process alone (megler.Processes.exiting throws Processes$Exited, left pending to unwind the calling thread); the
 * app's own process ends.
 */
N(Runtime_nativeExit_art)
{
    i32 status = c->args[0].i;
    mg_warn("java: Runtime.exit(%d) under ART", (int)status);
    {   /* (Not mg_dvm_class_exists: from a native of the boot class path it sees no class of the framework.) */
        mg_jvalue arg;
        mg_jobj *e;
        arg.j = 0;
        arg.i = status;
        char said[200];
        const char *what;
        if (mg_dvm_call_static("megler/Processes", "exiting", "(I)V", &arg, NULL) && !mg_dvm_pending()) {
            /* the app's own process: it ends */
        } else if ((e = mg_dvm_pending()) != NULL && (what = mg_dvm_describe_pending(said, sizeof(said))) != NULL
                   && !strncmp(what, "megler.Processes$Exited", 23)) {
            /* (By its name: under ART the bridge has no class of Megler's runtime to test the exception against.) */
            return;
        } else {
            what = mg_dvm_pending() ? mg_dvm_describe_pending(said, sizeof(said)) : NULL;
            if (what) mg_warn("java: exit: the app's process ends; Processes.exiting threw %s", what);
            mg_dvm_clear_pending();
        }
    }
    ((void (*)(i32))mg_bionic_find("exit"))(status);  /* the layer's exit, as the app's own would be */
}

static const mg_jhle k_art_on_art[] = {
    { "megler/ServiceClassLoader", "openApk", NULL, ServiceClassLoader_openApk_art },
    { "megler/ServiceClassLoader", "addAppLibraries", NULL, ServiceClassLoader_addAppLibraries_art },
    { "sun/nio/ch/SharedFileLockTable", "scope", NULL, code_scope_art },
    { "sun/security/jca/Providers", "meglerScope", NULL, code_scope_art },
    { "java/lang/Runtime", "nativeExit", NULL, Runtime_nativeExit_art },
    { "java/lang/UNIXProcess", "forkAndExec", NULL, UNIXProcess_forkAndExec },
    { "java/lang/UNIXProcess", "initIDs", NULL, UNIXProcess_initIDs },
    { NULL, NULL, NULL, NULL },
};

void mg_dvm_art_register_on_art(void) { mg_dvm_register(k_art_on_art); }

static const mg_jhle k_art_nothing[] = {
    { "dalvik/system/VMRuntime", NULL, NULL, nothing },
    { "dalvik/system/VMDebug", NULL, NULL, nothing },
    { "dalvik/system/ZygoteHooks", NULL, NULL, nothing },
    { "org/apache/harmony/dalvik/ddmc/DdmServer", NULL, NULL, nothing },
    { "org/apache/harmony/dalvik/ddmc/DdmVmInternal", NULL, NULL, nothing },
    { NULL, NULL, NULL, NULL },
};

static const mg_jhle k_art[] = {
    { "java/lang/Object", "identityHashCodeNative", NULL, Object_identityHashCodeNative },
    { "java/lang/Object", "internalClone", NULL, Object_internalClone },
    { "java/lang/Object", "wait", "()V", Object_wait },
    { "java/lang/Object", "wait", "(JI)V", Object_waitJI },
    { "java/lang/Object", "notify", NULL, Object_notify },
    { "java/lang/Object", "notifyAll", NULL, Object_notifyAll },

    { "java/lang/String", "charAt", NULL, String_charAt },
    { "java/lang/String", "compareTo", "(Ljava/lang/String;)I", String_compareTo },
    { "java/lang/String", "concat", NULL, String_concat },
    { "java/lang/String", "doReplace", NULL, String_doReplace },
    { "java/lang/String", "fastSubstring", NULL, String_fastSubstring },
    { "java/lang/String", "getCharsNoCheck", NULL, String_getCharsNoCheck },
    { "java/lang/String", "intern", NULL, String_intern },
    { "java/lang/String", "toCharArray", NULL, String_toCharArray },
    { "java/lang/StringFactory", "newStringFromBytes", "([BIII)Ljava/lang/String;", StringFactory_newStringFromBytes },
    { "java/lang/StringFactory", "newStringFromChars", "(II[C)Ljava/lang/String;", StringFactory_newStringFromChars },
    { "java/lang/StringFactory", "newStringFromString", "(Ljava/lang/String;)Ljava/lang/String;", StringFactory_newStringFromString },
    { "libcore/util/CharsetUtils", "asciiBytesToChars", NULL, bytes_to_chars },
    { "libcore/util/CharsetUtils", "isoLatin1BytesToChars", NULL, bytes_to_chars },
    { "libcore/util/CharsetUtils", "toAsciiBytes", NULL, chars_to_bytes },
    { "libcore/util/CharsetUtils", "toIsoLatin1Bytes", NULL, chars_to_bytes },
    { "libcore/util/CharsetUtils", "toUtf8Bytes", NULL, CharsetUtils_toUtf8Bytes },

    { "java/lang/System", "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V", System_arraycopy },
    ARRAYCOPY("C", "arraycopyCharUnchecked"), ARRAYCOPY("B", "arraycopyByteUnchecked"), ARRAYCOPY("S", "arraycopyShortUnchecked"),
    ARRAYCOPY("I", "arraycopyIntUnchecked"), ARRAYCOPY("J", "arraycopyLongUnchecked"), ARRAYCOPY("F", "arraycopyFloatUnchecked"),
    ARRAYCOPY("D", "arraycopyDoubleUnchecked"), ARRAYCOPY("Z", "arraycopyBooleanUnchecked"),

    { "java/lang/Thread", "currentThread", NULL, Thread_currentThread },
    { "java/lang/Thread", "nativeCreate", NULL, Thread_nativeCreate },
    { "java/lang/Thread", "interrupted", NULL, Thread_interrupted },
    { "java/lang/Thread", "isInterrupted", NULL, Thread_isInterrupted },
    { "java/lang/Thread", "nativeInterrupt", NULL, Thread_nativeInterrupt },
    { "java/lang/Thread", "nativeHoldsLock", NULL, Thread_nativeHoldsLock },
    { "java/lang/Thread", "nativeGetStatus", NULL, Thread_nativeGetStatus },
    { "java/lang/Thread", "nativeSetName", NULL, Thread_nothing },
    { "java/lang/Thread", "nativeSetPriority", NULL, Thread_nothing },
    { "java/lang/Thread", "sleep", "(Ljava/lang/Object;JI)V", Thread_sleep },
    { "java/lang/Thread", "yield", NULL, Thread_yield },

    { "java/lang/Throwable", "nativeFillInStackTrace", NULL, Throwable_nativeFillInStackTrace },
    { "java/lang/Throwable", "nativeGetStackTrace", NULL, Throwable_nativeGetStackTrace },
    { "dalvik/system/VMStack", "getStackClass2", NULL, VMStack_getStackClass2 },
    { "dalvik/system/VMStack", "getThreadStackTrace", NULL, VMStack_getThreadStackTrace },
    { "dalvik/system/VMStack", "getCallingClassLoader", NULL, VMStack_getCallingClassLoader },
    { "java/lang/Runtime", "runFinalization0", NULL, Runtime_runFinalization0 },
    { "java/lang/Runtime", "gc", NULL, Runtime_gc },
    { "dalvik/system/VMRuntime", "registerNativeAllocation", NULL, VMRuntime_registerNativeAllocation },
    { "dalvik/system/VMRuntime", "registerNativeFree", NULL, VMRuntime_registerNativeFree },
    { "java/lang/UNIXProcess", "forkAndExec", NULL, UNIXProcess_forkAndExec },
    { "java/lang/UNIXProcess", "initIDs", NULL, UNIXProcess_initIDs },
#ifdef MG_WP81
    { "java/lang/UNIXProcess", "waitForProcessExit", "(I)I", UNIXProcess_waitForProcessExit },
    { "java/lang/UNIXProcess", "destroyProcess", "(I)V", UNIXProcess_destroyProcess },
#endif
    { "java/lang/Package", "getSystemPackage0", NULL, Class_null },
    { "java/lang/Package", "getSystemPackages0", NULL, Package_getSystemPackages0 },
    { "dalvik/system/VMStack", "getClosestUserClassLoader", NULL, VMStack_getClosestUserClassLoader },
    { "sun/nio/ch/SharedFileLockTable", "scope", NULL, code_scope },
    { "sun/security/jca/Providers", "meglerScope", NULL, code_scope },
    { "dalvik/system/VMStack", "fillStackTraceElements", NULL, nothing },
    { "dalvik/system/VMStack", "getAnnotatedThreadStackTrace", NULL, Class_null },

    { "dalvik/system/VMRuntime", "bootClassPath", NULL, VMRuntime_bootClassPath },
    { "dalvik/system/VMRuntime", "classPath", NULL, VMRuntime_classPath },
    { "dalvik/system/VMRuntime", "vmVersion", NULL, VMRuntime_vmVersion },
    { "dalvik/system/VMRuntime", "vmLibrary", NULL, VMRuntime_vmLibrary },
    { "dalvik/system/VMRuntime", "vmInstructionSet", NULL, VMRuntime_instructionSet },
    { "dalvik/system/VMRuntime", "getCurrentInstructionSet", NULL, VMRuntime_instructionSet },
    { "dalvik/system/VMRuntime", "properties", NULL, VMRuntime_properties },
    { "dalvik/system/VMRuntime", "getTargetHeapUtilization", NULL, VMRuntime_getTargetHeapUtilization },
    { "dalvik/system/VMRuntime", "newNonMovableArray", NULL, VMRuntime_newNonMovableArray },
    { "dalvik/system/VMRuntime", "newUnpaddedArray", NULL, VMRuntime_newArray },
    { "dalvik/system/VMRuntime", "addressOf", NULL, VMRuntime_addressOf },

    { "java/lang/Class", "getNameNative", NULL, Class_getNameNative },
    { "java/lang/Class", "getPrimitiveClass", NULL, Class_getPrimitiveClass },
    { "megler/ServiceClassLoader", "openApk", NULL, ServiceClassLoader_openApk },
    { "megler/ServiceClassLoader", "findClassNative", NULL, ServiceClassLoader_findClassNative },
    { "megler/ServiceClassLoader", "addAppLibraries", NULL, ServiceClassLoader_addAppLibraries },
    { "java/lang/Class", "classForName", NULL, Class_classForName },
    { "java/lang/Class", "getInterfacesInternal", NULL, Class_getInterfacesInternal },
    { "java/lang/Class", "newInstance", NULL, Class_newInstance },
    { "java/lang/Class", "getInnerClassFlags", NULL, Class_getInnerClassFlags },
    { "java/lang/Class", "isAnonymousClass", NULL, Class_false },
    { "java/lang/Class", "isDeclaredAnnotationPresent", NULL, Class_false },
    { "java/lang/Class", "getDeclaredAnnotation", NULL, Class_null },
    { "java/lang/Class", "getSignatureAnnotation", NULL, Class_null },
    { "java/lang/Class", "getEnclosingClass", NULL, Class_null },
    { "java/lang/Class", "getDeclaringClass", NULL, Class_null },
    { "java/lang/Class", "getEnclosingMethodNative", NULL, Class_null },
    { "java/lang/Class", "getEnclosingConstructorNative", NULL, Class_null },
    { "java/lang/Class", "getInnerClassName", NULL, Class_null },
    { "megler/security/SystemRandom", "engineNextBytes", NULL, SystemRandom_engineNextBytes },
    { "megler/runtime/PhoneTimeZone", "getId", NULL, PhoneTimeZone_getId },
    { "dalvik/system/DexFile", "openDexFileNative", NULL, DexFile_openDexFileNative },
    { "dalvik/system/DexFile", "createCookieWithArray", NULL, DexFile_createCookieWithArray },
    { "dalvik/system/DexFile", "createCookieWithDirectBuffer", NULL, DexFile_createCookieWithDirectBuffer },
    { "dalvik/system/DexFile", "defineClassNative", NULL, DexFile_defineClassNative },
    { "dalvik/system/DexFile", "getClassNameList", NULL, DexFile_getClassNameList },
    { "dalvik/system/DexFile", "closeDexFile", NULL, DexFile_true },
    /* Nothing is compiled ahead of time or optimised here: every other question about that is answered no, none, zero. */
    { "dalvik/system/DexFile", NULL, NULL, Class_null },
    { "java/lang/VMClassLoader", "findLoadedClass", NULL, VMClassLoader_findLoadedClass },
    { "java/lang/VMClassLoader", "getBootClassPathEntries", NULL, VMClassLoader_getBootClassPathEntries },

    { "java/util/concurrent/atomic/AtomicLong", "VMSupportsCS8", NULL, AtomicLong_VMSupportsCS8 },
    { "java/lang/ref/Reference", "getReferent", NULL, Reference_getReferent },
    { "java/lang/ref/Reference", "clearReferent", NULL, Reference_clearReferent },
    { "java/lang/ref/FinalizerReference", "getReferent", NULL, Reference_getReferent },
    { "java/lang/ref/FinalizerReference", "makeCircularListIfUnenqueued", NULL, Class_false },
    { "java/lang/reflect/Array", "createObjectArray", NULL, Array_createObjectArray },
    { "java/lang/reflect/Array", "createMultiArray", NULL, Array_createMultiArray },

    UNSAFE(Boolean, "Z"), UNSAFE(Byte, "B"), UNSAFE(Char, "C"), UNSAFE(Short, "S"), UNSAFE(Int, "I"), UNSAFE(Float, "F"), UNSAFE(Double, "D"),
    { "sun/misc/Unsafe", "getLong", "(Ljava/lang/Object;J)J", Unsafe_getLong },
    { "sun/misc/Unsafe", "putLong", "(Ljava/lang/Object;JJ)V", Unsafe_putLong },
    { "sun/misc/Unsafe", "getLong", "(J)J", Unsafe_getLongAt },
    { "sun/misc/Unsafe", "putLong", "(JJ)V", Unsafe_putLongAt },
    { "sun/misc/Unsafe", "getLongVolatile", NULL, Unsafe_getLong },
    { "sun/misc/Unsafe", "putLongVolatile", NULL, Unsafe_putLong },
    { "sun/misc/Unsafe", "putOrderedLong", NULL, Unsafe_putLong },
    { "sun/misc/Unsafe", "getIntVolatile", NULL, Unsafe_getInt },
    { "sun/misc/Unsafe", "putIntVolatile", NULL, Unsafe_putInt },
    { "sun/misc/Unsafe", "putOrderedInt", NULL, Unsafe_putInt },
    { "sun/misc/Unsafe", "getObject", NULL, Unsafe_getObject },
    { "sun/misc/Unsafe", "getObjectVolatile", NULL, Unsafe_getObject },
    { "sun/misc/Unsafe", "putObject", NULL, Unsafe_putObject },
    { "sun/misc/Unsafe", "putObjectVolatile", NULL, Unsafe_putObject },
    { "sun/misc/Unsafe", "putOrderedObject", NULL, Unsafe_putObject },
    { "sun/misc/Unsafe", "compareAndSwapInt", NULL, Unsafe_compareAndSwapInt },
    { "sun/misc/Unsafe", "compareAndSwapLong", NULL, Unsafe_compareAndSwapLong },
    { "sun/misc/Unsafe", "compareAndSwapObject", NULL, Unsafe_compareAndSwapObject },
    { "sun/misc/Unsafe", "getArrayBaseOffsetForComponentType", NULL, Unsafe_arrayBaseOffset },
    { "sun/misc/Unsafe", "getArrayIndexScaleForComponentType", NULL, Unsafe_arrayIndexScale },
    { "sun/misc/Unsafe", "addressSize", NULL, Unsafe_addressSize },
    { "sun/misc/Unsafe", "pageSize", NULL, Unsafe_pageSize },
    { "sun/misc/Unsafe", "allocateMemory", NULL, Unsafe_allocateMemory },
    { "sun/misc/Unsafe", "freeMemory", NULL, Unsafe_freeMemory },
    { "sun/misc/Unsafe", "setMemory", NULL, Unsafe_setMemory },
    { "sun/misc/Unsafe", "copyMemory", NULL, Unsafe_copyMemory },
    { "sun/misc/Unsafe", "copyMemoryToPrimitiveArray", NULL, Unsafe_copyMemoryToArray },
    { "sun/misc/Unsafe", "copyMemoryFromPrimitiveArray", NULL, Unsafe_copyMemoryFromArray },
    { "sun/misc/Unsafe", "allocateInstance", NULL, Unsafe_allocateInstance },
    { "sun/misc/Unsafe", "loadFence", NULL, nothing },
    { "sun/misc/Unsafe", "storeFence", NULL, nothing },
    { "sun/misc/Unsafe", "fullFence", NULL, nothing },
    { NULL, NULL, NULL, NULL },
};

bool mg_dvm_art_start(void)
{
    g_dvm.libcore = true;
    g_dvm.fill_mirror = fill_mirror;
    /* The runtime's own three classes, after libcore's on the boot class path (this is before the runtime counts as running: they are boot classes). */
    mg_dvm_add_dex(k_dvm_art_dex, k_dvm_art_dex_size, "megler-runtime.dex");
    g_providers_name = mg_dvm_intern("sun/security/jca/Providers");
    g_timezone_name = mg_dvm_intern("java/util/TimeZone");
    g_vmruntime_name = mg_dvm_intern("dalvik/system/VMRuntime");
    g_conscrypt_platform_name = mg_dvm_intern("com/android/org/conscrypt/Platform");
    g_dvm.before_init = before_init;
    mg_dvm_register(k_art_nothing);
    mg_dvm_register(k_art);
    mg_dvm_art_reflect_start();
    mg_dvm_art_annot_start();
    mg_dvm_art_host_start();
    mg_dvm_hook_start();
    g_dvm.c_string_factory = mg_dvm_find_class("java/lang/StringFactory");
    if (!g_dvm.c_string_factory) {
        mg_err("dvm: the boot class path has java.lang.StringFactory and it cannot be linked");
        mg_dvm_clear_pending();
        return false;
    }
    return true;
}
