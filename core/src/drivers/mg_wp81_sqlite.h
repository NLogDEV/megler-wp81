/* Idle write statements for the phone's Java SQLite bridge. SQLiteProgram
 * prepares once for metadata and again for execution. Only hand out a
 * statement to one caller at a time. Never retain result sets or bindings. */
enum { PHONE_DATABASES = 16, PHONE_WRITES = 4, PHONE_WRITE_BYTES = 16384 };
typedef struct {
    sqlite3 *db;
    sqlite3_stmt *idle[PHONE_WRITES];
    unsigned next;
} phone_sql_cache;

static phone_sql_cache phone_databases[PHONE_DATABASES];
static mg_lock phone_sql_lock = MG_LOCK_NAMED("SQLite idle statements");

/* Called under phone_sql_lock. An unregistered connection works uncached. */
static phone_sql_cache *phone_database(sqlite3 *db)
{
    int i;
    for (i = 0; i < PHONE_DATABASES; ++i)
        if (phone_databases[i].db == db) return &phone_databases[i];
    return NULL;
}

static void phone_sql_open(sqlite3 *db)
{
    phone_sql_cache *cache;
    mg_lock_acquire(&phone_sql_lock);
    cache = phone_database(NULL);
    if (cache) cache->db = db;
    mg_lock_release(&phone_sql_lock);
}

static void phone_sql_close(sqlite3 *db)
{
    phone_sql_cache *cache, removed = {0};
    int i;
    mg_lock_acquire(&phone_sql_lock);
    cache = phone_database(db);
    if (cache) {
        removed = *cache;
        memset(cache, 0, sizeof(*cache));
    }
    mg_lock_release(&phone_sql_lock);
    for (i = 0; i < PHONE_WRITES; ++i) sqlite3_finalize(removed.idle[i]);
    /* Outstanding callers can still finalize, but cannot return items. */
    sqlite3_close_v2(db);
}

static bool phone_sql_write(const char *sql)
{
    if (!sql) return false;
    while (*sql == ' ' || *sql == '\n' || *sql == '\t' || *sql == '\r') ++sql;
    switch (*sql) {
    case 'i': case 'I': return !sqlite3_strnicmp(sql, "INSERT", 6);
    case 'u': case 'U': return !sqlite3_strnicmp(sql, "UPDATE", 6);
    case 'd': case 'D': return !sqlite3_strnicmp(sql, "DELETE", 6);
    case 'r': case 'R': return !sqlite3_strnicmp(sql, "REPLACE", 7);
    default: return false;
    }
}

static sqlite3_stmt *phone_sql_prepare(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    if (phone_sql_write(sql)) {
        phone_sql_cache *cache;
        int i;
        mg_lock_acquire(&phone_sql_lock);
        cache = phone_database(db);
        for (i = 0; cache && i < PHONE_WRITES; ++i) {
            if (cache->idle[i] && !strcmp(sqlite3_sql(cache->idle[i]), sql)) {
                st = cache->idle[i];
                cache->idle[i] = NULL;
                cache->next = i;
                break;
            }
        }
        mg_lock_release(&phone_sql_lock);
    }
    /* v2 keeps the SQL and automatically recompiles after a schema change. */
    if (!st) sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    return st;
}

static void phone_sql_finish(sqlite3_stmt *st)
{
    if (phone_sql_write(sqlite3_sql(st)) && !sqlite3_column_count(st)
        && sqlite3_reset(st) == SQLITE_OK && sqlite3_clear_bindings(st) == SQLITE_OK
        && sqlite3_stmt_status(st, SQLITE_STMTSTATUS_MEMUSED, 0) <= PHONE_WRITE_BYTES) {
        sqlite3 *db = sqlite3_db_handle(st);
        phone_sql_cache *cache;
        mg_lock_acquire(&phone_sql_lock);
        cache = phone_database(db);
        if (cache) {
            unsigned slot = cache->next;
            sqlite3_stmt *old = cache->idle[slot];
            cache->idle[slot] = st;
            cache->next = (slot + 1) % PHONE_WRITES;
            st = old;
        }
        mg_lock_release(&phone_sql_lock);
    }
    sqlite3_finalize(st);
}
