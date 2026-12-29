/* Host regression for the same statement cache included by mg_java_sqlite.c. */
#include <assert.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef pthread_mutex_t mg_lock;
#define MG_LOCK_NAMED(name) PTHREAD_MUTEX_INITIALIZER
#define mg_lock_acquire pthread_mutex_lock
#define mg_lock_release pthread_mutex_unlock
#include "../../core/src/drivers/mg_wp81_sqlite.h"

static const char insert[] = "INSERT INTO log(value) VALUES(?)";

static void execute(sqlite3 *db, const char *sql)
{
    assert(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
}

static sqlite3 *open_db(void)
{
    sqlite3 *db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    phone_sql_open(db);
    execute(db, "CREATE TABLE log(value UNIQUE)");
    return db;
}

static int count(sqlite3 *db, const char *query)
{
    sqlite3_stmt *st = phone_sql_prepare(db, query);
    assert(st && sqlite3_step(st) == SQLITE_ROW);
    int n = sqlite3_column_int(st, 0);
    phone_sql_finish(st);
    return n;
}

static void *worker(void *arg)
{
    sqlite3 *db = arg;
    for (int i = 0; i < 200; ++i) {
        sqlite3_stmt *st = phone_sql_prepare(db, insert);
        assert(st && sqlite3_step(st) == SQLITE_DONE);
        phone_sql_finish(st);
    }
    return NULL;
}

int main(void)
{
    sqlite3 *db = open_db(), *other = open_db();
    sqlite3_stmt *a = phone_sql_prepare(db, insert);
    assert(a && sqlite3_bind_blob(a, 1, "data", 4, SQLITE_TRANSIENT) == SQLITE_OK);
    assert(sqlite3_step(a) == SQLITE_DONE);
    phone_sql_finish(a);
    sqlite3_stmt *b = phone_sql_prepare(db, insert);
    assert(b == a);
    sqlite3_stmt *second = phone_sql_prepare(db, insert);
    assert(second && second != b);
    assert(sqlite3_step(b) == SQLITE_DONE);
    phone_sql_finish(b);
    assert(sqlite3_bind_text(second, 1, "x", 1, SQLITE_TRANSIENT) == SQLITE_OK);
    assert(sqlite3_step(second) == SQLITE_DONE);
    phone_sql_finish(second);
    execute(db, "ALTER TABLE log ADD COLUMN extra");
    execute(db, "BEGIN");
    worker(db);
    assert(count(db, "SELECT count(*) FROM log WHERE value IS NULL") == 201);
    execute(db, "ROLLBACK");
    assert(count(db, "SELECT count(*) FROM log") == 3);
    assert(count(other, "SELECT count(*) FROM log") == 0);
    assert(!phone_sql_prepare(db, "INSERT INTO broken"));
    sqlite3_stmt *bad = phone_sql_prepare(db, insert);
    sqlite3_bind_text(bad, 1, "x", 1, SQLITE_STATIC);
    assert(sqlite3_step(bad) == SQLITE_CONSTRAINT);
    phone_sql_finish(bad);
    pthread_t writers[4];
    for (int i = 0; i < 4; ++i) assert(!pthread_create(&writers[i], NULL, worker, db));
    for (int i = 0; i < 4; ++i) assert(!pthread_join(writers[i], NULL));
    assert(count(db, "SELECT count(*) FROM log WHERE value IS NULL") == 801);
    for (int i = 0; i < 20; ++i) {
        char sql[80];
        snprintf(sql, sizeof(sql), "UPDATE log SET extra=%d WHERE value='x'", i);
        sqlite3_stmt *st = phone_sql_prepare(db, sql);
        assert(st && sqlite3_step(st) == SQLITE_DONE);
        phone_sql_finish(st);
    }
    int idle = 0;
    for (sqlite3_stmt *st = sqlite3_next_stmt(db, NULL); st; st = sqlite3_next_stmt(db, st)) {
        assert(!sqlite3_column_count(st) && !sqlite3_stmt_busy(st));
        ++idle;
    }
    assert(idle <= PHONE_WRITES);
    a = phone_sql_prepare(db, insert);
    phone_sql_close(db);
    phone_sql_finish(a);
    phone_sql_close(other);
    assert(sqlite3_memory_used() == 0);
    puts("SQLite reuse, bindings, schema, rollback, concurrency, eviction and close passed");
    return 0;
}
