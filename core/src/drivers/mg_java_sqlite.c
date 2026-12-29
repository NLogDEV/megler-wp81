/*
 * megler.Sqlite: databases for a Java app.
 *
 * The framework's android.database.sqlite is Java over 29 native methods that
 * are SQLite's C API almost one for one: a database is its sqlite3 *, a
 * statement its sqlite3_stmt *, both held by Java as longs. This is those
 * methods, on the SQLite compiled into the core (sqlite/mg_sqlite.h), over the
 * host layer's files. The two collations Android registers on every
 * connection, LOCALIZED and UNICODE, are registered here too, since apps name
 * them in their schemas: LOCALIZED compares without regard to ASCII case,
 * UNICODE byte by byte (Android's own use ICU).
 *
 * A path is the app's, as Android names it (/data/data/<package>/databases/x.db);
 * SQLite is given the host's path for it. ":memory:" and the empty name stay
 * what they are to SQLite.
 *
 * Where the core was built without SQLite every method answers as a database
 * that cannot be opened -- SQLiteCantOpenDatabaseException in the app, which
 * apps are written to survive -- and the log says once, in a sentence, that
 * this build has none and what would give it one.
 */
#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../dvm/mg_dvm_internal.h"
#include "../sqlite/mg_sqlite.h"
#include "mg_java.h"

#define N(name) static void name(mg_jcall *c)

#if defined(MG_HAVE_SQLITE) && MG_HAVE_SQLITE

#include "sqlite3.h"
#ifdef MG_WP81
#include "mg_wp81_sqlite.h"
#endif

#define DB ((sqlite3 *)(mg_addr)c->args[0].j)
#define ST ((sqlite3_stmt *)(mg_addr)c->args[0].j)

/* Why the last open failed: asked for with a database of 0, which is what a failed open hands back. */
static char g_open_error[512];
static mg_lock g_open_lock = MG_LOCK_NAMED("SQLite's opening lock");

static int collate_nocase(void *user, int na, const void *a, int nb, const void *b)
{
    int n = na < nb ? na : nb, r = sqlite3_strnicmp((const char *)a, (const char *)b, n);
    (void)user;
    return r ? r : na - nb;
}

static int collate_binary(void *user, int na, const void *a, int nb, const void *b)
{
    int n = na < nb ? na : nb, r = memcmp(a, b, (size_t)n);
    (void)user;
    return r ? r : na - nb;
}

/* Whether the file is a database in the write-ahead log's format: bytes 18 and 19 of its header 2. */
static bool wal_format(const char *host)
{
    unsigned char head[20];
    int err = 0;
    bool wal;
    mg_file *f = mg_file_open(host, MG_O_READ, &err);
    if (!f) return false;
    wal = mg_file_pread(f, head, sizeof(head), 0, NULL) == (i64)sizeof(head) && head[18] == 2 && head[19] == 2;
    mg_file_close(f);
    return wal;
}

/*
 * A database file in the write-ahead log's format -- bytes 18 and 19 of its header 2 -- made one of the rollback journal's.
 * The core's SQLite has no shared memory (sqlite/mg_sqlite.c), so it cannot open such a file at all: the first statement
 * on it fails with SQLITE_CANTOPEN. Android writes its databases so, and they come back so from a backup: WhatsApp's
 * restore from Google Drive ended in "unable to open database file (code 14) ... PRAGMA journal_mode=WAL" on every
 * worker that opened its databases (0.1.0.672). In exclusive locking mode SQLite keeps the log's index in its own memory
 * and needs none shared; journal_mode=DELETE then copies whatever the -wal holds into the database and writes the
 * header's bytes as 1. Under the open lock, so that the app's threads opening the same file at once convert it once.
 */
static void unwal(const char *host, const char *path)
{
    sqlite3 *db = NULL;
    int rc;
    if (!wal_format(host)) return;
    rc = sqlite3_open_v2(host, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        rc = sqlite3_exec(db, "PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);
    }
    mg_info("sqlite: %s was in the write-ahead log's format, which this SQLite cannot open: %s", path,
            rc == SQLITE_OK ? "made a rollback journal's, its log written into it" : db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    if (db) sqlite3_close(db);
}

/*
 * open(path, flags): Android's OPEN_READONLY (1) and CREATE_IF_NECESSARY (0x10000000). The handle, or 0.
 *
 * A file in the write-ahead log's format opened only to be read is read as it is (mg_sqlite_read_wal): the log's index
 * in the connection's own memory, the file left in its format. Apple Music 4.0.0 moves its stores out of the databases its
 * native SQLite keeps so (mpl_db/accounts.sqlitedb and the like, opened OPEN_READONLY); each open failed at its first
 * statement, "unable to open database file", the app took that for a failed migration and kept its old stores for good,
 * whose account has no status: it ended at its main screen on AccountStatusNative.supportsITunesMatch() (0.1.0.826).
 */
N(Sqlite_open)
{
    const char *path = mg_dvm_string_utf8(c->args[0].l);
    int asked = c->args[1].i, flags = (asked & 1) ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, rc;
    char *host = NULL;
    sqlite3 *db = NULL;
    bool read_wal = false;
    c->ret.j = 0;
    if (asked & 0x10000000) flags |= SQLITE_OPEN_CREATE;
    flags |= SQLITE_OPEN_FULLMUTEX;
    if (!mg_sqlite_start()) {
        mg_lock_acquire(&g_open_lock);
        mg_strlcpy(g_open_error, "SQLite would not start (code 1)", sizeof(g_open_error));
        mg_lock_release(&g_open_lock);
        return;
    }
    if (path && path[0] && strcmp(path, ":memory:")) host = mg_fs_host_path(path);
    if (host && !(asked & 1)) {
        mg_lock_acquire(&g_open_lock);
        unwal(host, path);
        mg_lock_release(&g_open_lock);
    } else if (host) {
        read_wal = wal_format(host);
    }
    rc = sqlite3_open_v2(host ? host : path && path[0] ? path : ":memory:", &db, flags, NULL);
    if (rc != SQLITE_OK) {
        mg_lock_acquire(&g_open_lock);
        snprintf(g_open_error, sizeof(g_open_error), "%s (code %d)", db ? sqlite3_errmsg(db) : sqlite3_errstr(rc), rc);
        mg_lock_release(&g_open_lock);
        mg_info("sqlite: %s could not be opened: %s", path ? path : "(no name)", g_open_error);
        if (db) sqlite3_close(db);
        free(host);
        return;
    }
    free(host);
    if (read_wal)
        mg_info("sqlite: %s is in the write-ahead log's format and opened only to be read: %s", path,
                mg_sqlite_read_wal(db) ? "read as it is, its log's index in the connection's own memory" : "it could not be made readable");
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 2500);
    sqlite3_create_collation(db, "LOCALIZED", SQLITE_UTF8, NULL, collate_nocase);
    sqlite3_create_collation(db, "UNICODE", SQLITE_UTF8, NULL, collate_binary);
#ifdef MG_WP81
    phone_sql_open(db);
#endif
    c->ret.j = (i64)(mg_addr)db;
}

N(Sqlite_close)
{
#ifdef MG_WP81
    if (DB) phone_sql_close(DB);
#else
    if (DB) sqlite3_close_v2(DB);
#endif
}

N(Sqlite_errmsg)
{
    if (DB) {
        c->ret.l = mg_dvm_new_string(sqlite3_errmsg(DB));
    } else {
        mg_lock_acquire(&g_open_lock);
        c->ret.l = mg_dvm_new_string(g_open_error);
        mg_lock_release(&g_open_lock);
    }
}

N(Sqlite_errcode) { c->ret.i = DB ? sqlite3_extended_errcode(DB) : SQLITE_CANTOPEN; }

N(Sqlite_exec)
{
    const char *sql = mg_dvm_string_utf8(c->args[1].l);
    c->ret.i = sql && DB ? sqlite3_exec(DB, sql, NULL, NULL, NULL) : SQLITE_MISUSE;
}

N(Sqlite_changes) { c->ret.i = DB ? sqlite3_changes(DB) : 0; }
N(Sqlite_lastInsertRowid) { c->ret.j = DB ? sqlite3_last_insert_rowid(DB) : 0; }
N(Sqlite_autocommit) { c->ret.i = DB ? sqlite3_get_autocommit(DB) : 1; }
N(Sqlite_busyTimeout) { if (DB) sqlite3_busy_timeout(DB, c->args[1].i); }

N(Sqlite_prepare)
{
    const char *sql = mg_dvm_string_utf8(c->args[1].l);
    sqlite3_stmt *st = NULL;
#ifdef MG_WP81
    if (sql && DB) st = phone_sql_prepare(DB, sql);
#else
    if (!sql || !DB || sqlite3_prepare_v2(DB, sql, -1, &st, NULL) != SQLITE_OK) st = NULL;
#endif
    c->ret.j = (i64)(mg_addr)st;
}

N(Sqlite_finalize)
{
#ifdef MG_WP81
    if (ST) phone_sql_finish(ST);
#else
    if (ST) sqlite3_finalize(ST);
#endif
}
N(Sqlite_reset) { c->ret.i = ST ? sqlite3_reset(ST) : SQLITE_MISUSE; }
N(Sqlite_clearBindings) { if (ST) sqlite3_clear_bindings(ST); }
N(Sqlite_paramCount) { c->ret.i = ST ? sqlite3_bind_parameter_count(ST) : 0; }
N(Sqlite_readOnly) { c->ret.i = ST ? sqlite3_stmt_readonly(ST) : 0; }
N(Sqlite_bindNull) { c->ret.i = ST ? sqlite3_bind_null(ST, c->args[1].i) : SQLITE_MISUSE; }
N(Sqlite_bindLong) { c->ret.i = ST ? sqlite3_bind_int64(ST, c->args[1].i, c->args[2].j) : SQLITE_MISUSE; }
N(Sqlite_bindDouble) { c->ret.i = ST ? sqlite3_bind_double(ST, c->args[1].i, c->args[2].d) : SQLITE_MISUSE; }

/* A string is bound as the UTF-16 Java keeps it in: nothing is converted on the way in, and SQLite stores it as the database's encoding. */
N(Sqlite_bindString)
{
    i32 n = 0;
    const u16 *s = c->args[2].l ? mg_dvm_string_utf16(c->args[2].l, &n) : NULL;
    if (!ST) c->ret.i = SQLITE_MISUSE;
    else c->ret.i = s ? sqlite3_bind_text16(ST, c->args[1].i, s, n * 2, SQLITE_TRANSIENT) : sqlite3_bind_null(ST, c->args[1].i);
}

N(Sqlite_bindBlob)
{
    mg_jobj *b = c->args[2].l;
    if (!ST) c->ret.i = SQLITE_MISUSE;
    /* (An empty array is an empty blob, not NULL: SQLite makes a NULL of a null pointer, so it is given a pointer.) */
    else c->ret.i = b ? sqlite3_bind_blob(ST, c->args[1].i, b->u.arr.len ? b->u.arr.data : (const void *)"", (int)b->u.arr.len, SQLITE_TRANSIENT) : sqlite3_bind_null(ST, c->args[1].i);
}

N(Sqlite_step) { c->ret.i = ST ? sqlite3_step(ST) : SQLITE_MISUSE; }
N(Sqlite_columnCount) { c->ret.i = ST ? sqlite3_column_count(ST) : 0; }

N(Sqlite_columnName)
{
    const char *name = ST ? sqlite3_column_name(ST, c->args[1].i) : NULL;
    c->ret.l = mg_dvm_new_string(name ? name : "");
}

/* Android's Cursor field types: NULL 0, INTEGER 1, FLOAT 2, STRING 3, BLOB 4. */
N(Sqlite_columnType)
{
    int t = ST ? sqlite3_column_type(ST, c->args[1].i) : SQLITE_NULL;
    c->ret.i = t == SQLITE_INTEGER ? 1 : t == SQLITE_FLOAT ? 2 : t == SQLITE_TEXT ? 3 : t == SQLITE_BLOB ? 4 : 0;
}

N(Sqlite_columnLong) { c->ret.j = ST ? sqlite3_column_int64(ST, c->args[1].i) : 0; }
N(Sqlite_columnDouble) { c->ret.d = ST ? sqlite3_column_double(ST, c->args[1].i) : 0; }

N(Sqlite_columnText)
{
    const void *s = ST ? sqlite3_column_text16(ST, c->args[1].i) : NULL;
    int n = s ? sqlite3_column_bytes16(ST, c->args[1].i) : 0;
    c->ret.l = s ? mg_dvm_new_string_utf16((const u16 *)s, n / 2) : NULL;
}

N(Sqlite_columnBlob)
{
    const void *b;
    int n;
    mg_jobj *a;
    c->ret.l = NULL;
    if (!ST || sqlite3_column_type(ST, c->args[1].i) == SQLITE_NULL) return;
    b = sqlite3_column_blob(ST, c->args[1].i);
    n = sqlite3_column_bytes(ST, c->args[1].i);
    a = mg_dvm_new_array("[B", n);
    if (a && n) memcpy(a->u.arr.data, b, (size_t)n);
    c->ret.l = a;
}

N(Sqlite_version) { c->ret.l = mg_dvm_new_string(sqlite3_libversion()); }

static const mg_jhle k_sqlite[] = {
    { "megler/Sqlite", "open", "(Ljava/lang/String;I)J", Sqlite_open },
    { "megler/Sqlite", "close", "(J)V", Sqlite_close },
    { "megler/Sqlite", "errmsg", "(J)Ljava/lang/String;", Sqlite_errmsg },
    { "megler/Sqlite", "errcode", "(J)I", Sqlite_errcode },
    { "megler/Sqlite", "exec", "(JLjava/lang/String;)I", Sqlite_exec },
    { "megler/Sqlite", "changes", "(J)I", Sqlite_changes },
    { "megler/Sqlite", "lastInsertRowid", "(J)J", Sqlite_lastInsertRowid },
    { "megler/Sqlite", "autocommit", "(J)I", Sqlite_autocommit },
    { "megler/Sqlite", "busyTimeout", "(JI)V", Sqlite_busyTimeout },
    { "megler/Sqlite", "prepare", "(JLjava/lang/String;)J", Sqlite_prepare },
    { "megler/Sqlite", "finalizeStatement", "(J)V", Sqlite_finalize },
    { "megler/Sqlite", "reset", "(J)I", Sqlite_reset },
    { "megler/Sqlite", "clearBindings", "(J)V", Sqlite_clearBindings },
    { "megler/Sqlite", "paramCount", "(J)I", Sqlite_paramCount },
    { "megler/Sqlite", "readOnly", "(J)I", Sqlite_readOnly },
    { "megler/Sqlite", "bindNull", "(JI)I", Sqlite_bindNull },
    { "megler/Sqlite", "bindLong", "(JIJ)I", Sqlite_bindLong },
    { "megler/Sqlite", "bindDouble", "(JID)I", Sqlite_bindDouble },
    { "megler/Sqlite", "bindString", "(JILjava/lang/String;)I", Sqlite_bindString },
    { "megler/Sqlite", "bindBlob", "(JI[B)I", Sqlite_bindBlob },
    { "megler/Sqlite", "step", "(J)I", Sqlite_step },
    { "megler/Sqlite", "columnCount", "(J)I", Sqlite_columnCount },
    { "megler/Sqlite", "columnName", "(JI)Ljava/lang/String;", Sqlite_columnName },
    { "megler/Sqlite", "columnType", "(JI)I", Sqlite_columnType },
    { "megler/Sqlite", "columnLong", "(JI)J", Sqlite_columnLong },
    { "megler/Sqlite", "columnDouble", "(JI)D", Sqlite_columnDouble },
    { "megler/Sqlite", "columnText", "(JI)Ljava/lang/String;", Sqlite_columnText },
    { "megler/Sqlite", "columnBlob", "(JI)[B", Sqlite_columnBlob },
    { "megler/Sqlite", "version", "()Ljava/lang/String;", Sqlite_version },
    { NULL, NULL, NULL, NULL },
};

#else

#define NO_SQLITE "this build of the layer has no SQLite in it (it is compiled in when build/sqlite/sqlite3.c is there: tools/sqlite-fetch.sh)"

/* open: no database; and the reason once, where a person reads it. */
N(Sqlite_open)
{
    mg_note_once("java: the app asked for a database (%s), and " NO_SQLITE ". Every database is one that cannot be opened.", mg_dvm_string_utf8(c->args[0].l) ? mg_dvm_string_utf8(c->args[0].l) : "?");
    c->ret.j = 0;
}
N(Sqlite_errmsg) { c->ret.l = mg_dvm_new_string(NO_SQLITE); }
/* SQLITE_CANTOPEN, which the framework makes SQLiteCantOpenDatabaseException of. */
N(Sqlite_errcode) { c->ret.i = 14; }
N(Sqlite_version) { c->ret.l = mg_dvm_new_string("none"); }
N(Sqlite_nothing) { c->ret.j = 0; }

static const mg_jhle k_sqlite[] = {
    { "megler/Sqlite", "open", NULL, Sqlite_open },
    { "megler/Sqlite", "errmsg", NULL, Sqlite_errmsg },
    { "megler/Sqlite", "errcode", NULL, Sqlite_errcode },
    { "megler/Sqlite", "version", NULL, Sqlite_version },
    { "megler/Sqlite", NULL, NULL, Sqlite_nothing },
    { NULL, NULL, NULL, NULL },
};

#endif

const mg_jhle *mg_java_sqlite_natives(void) { return k_sqlite; }
