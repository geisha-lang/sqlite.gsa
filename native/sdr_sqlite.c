/*
 * Thin, GC-safe C11 shim for SQLite3 (`sqlite.sdr`).
 *
 * Concurrency & GC safepoint invariant:
 * - Blocking / SQLite C calls (`sdr_sqlite_open_raw`, `sdr_sqlite_prepare_raw`) run
 *   outside `gc_foreign_ptr_new` so Sidra's `THR_BLOCKED` wrapper never races
 *   with STW collection.
 * - `sdr_sqlite_adopt_db` / `sdr_sqlite_adopt_stmt` are declared `extern noalloc`
 *   in Sidra so they run in `THR_RUNNING` and register `ForeignPtr` cleanup
 *   finalizers (`sqlite3_close_v2` / `sqlite3_finalize`) safely.
 */

#include <sqlite3.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*gc_cleanup_fn)(void *arg);
extern void *gc_foreign_ptr_new(void *raw_ptr, gc_cleanup_fn fn, size_t external_bytes);

typedef struct {
    sqlite3 *db;
    int32_t closed;
} sdr_sqlite_db_t;

typedef struct {
    sqlite3_stmt *stmt;
    int32_t closed;
} sdr_sqlite_stmt_t;

static _Thread_local int32_t g_err_code = 0;
static _Thread_local int32_t g_err_ext = 0;
static _Thread_local char g_err_msg[1024];
static _Thread_local int64_t g_last_exec_changes = 0;

static void set_err(int32_t code, int32_t ext, const char *msg)
{
    g_err_code = code;
    g_err_ext = ext;
    if (msg == NULL) {
        g_err_msg[0] = '\0';
    } else {
        snprintf(g_err_msg, sizeof(g_err_msg), "%s", msg);
    }
}

static void set_db_err(sqlite3 *db, int32_t fallback_rc)
{
    int32_t fb_primary = fallback_rc & 0xFF;
    if (db == NULL) {
        set_err(fb_primary, fallback_rc, sqlite3_errstr(fallback_rc));
        return;
    }
    int raw_code = sqlite3_errcode(db);
    int ext = sqlite3_extended_errcode(db);
    int primary = (raw_code != 0 ? raw_code : fallback_rc) & 0xFF;
    const char *msg =
        (raw_code != 0 && (raw_code & 0xFF) == fb_primary)
            ? sqlite3_errmsg(db)
            : sqlite3_errstr(fallback_rc);
    set_err(primary, ext != 0 ? ext : fallback_rc,
            msg ? msg : sqlite3_errstr(fallback_rc));
}

int32_t sdr_sqlite_last_err_code(void)
{
    return g_err_code;
}

int32_t sdr_sqlite_last_err_ext(void)
{
    return g_err_ext;
}

const char *sdr_sqlite_last_err_msg(void)
{
    return g_err_msg;
}

int64_t sdr_sqlite_last_exec_changes(void)
{
    return g_last_exec_changes;
}

const char *sdr_sqlite_libversion(void)
{
    return sqlite3_libversion();
}

static void sdr_sqlite_db_finalize(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL) return;
    if (!box->closed && box->db != NULL) {
        sqlite3_close_v2(box->db);
        box->db = NULL;
        box->closed = 1;
    }
    free(box);
}

static void sdr_sqlite_stmt_finalize(void *raw)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL) return;
    if (!box->closed && box->stmt != NULL) {
        sqlite3_finalize(box->stmt);
        box->stmt = NULL;
        box->closed = 1;
    }
    free(box);
}

/* mode: 0 = ReadWriteCreate, 1 = ReadWrite, 2 = ReadOnly. Never calls gc_* inside THR_BLOCKED. */
void *sdr_sqlite_open_raw(const char *path, int32_t mode)
{
    set_err(0, 0, NULL);
    if (path == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite path is NULL");
        return NULL;
    }

    int flags = SQLITE_OPEN_URI;
    if (mode == 2) {
        flags |= SQLITE_OPEN_READONLY;
    } else if (mode == 1) {
        flags |= SQLITE_OPEN_READWRITE;
    } else {
        flags |= SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    }

    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, flags, NULL);
    if (rc != SQLITE_OK) {
        set_db_err(db, rc);
        if (db != NULL) sqlite3_close_v2(db);
        return NULL;
    }

    sqlite3_extended_result_codes(db, 1);

    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)calloc(1, sizeof(sdr_sqlite_db_t));
    if (box == NULL) {
        sqlite3_close_v2(db);
        set_err(SQLITE_NOMEM, SQLITE_NOMEM, "out of memory allocating DB handle");
        return NULL;
    }
    box->db = db;
    box->closed = 0;
    return box;
}

/* Must be called via `extern noalloc` in THR_RUNNING state. */
void *sdr_sqlite_adopt_db(void *raw)
{
    if (raw == NULL) return gc_foreign_ptr_new(NULL, NULL, 0);
    return gc_foreign_ptr_new(raw, sdr_sqlite_db_finalize, 4096);
}

int32_t sdr_sqlite_db_is_open(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    return (box != NULL && !box->closed && box->db != NULL) ? 1 : 0;
}

int32_t sdr_sqlite_close(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed) return 0;
    int rc = SQLITE_OK;
    if (box->db != NULL) {
        rc = sqlite3_close_v2(box->db);
        box->db = NULL;
    }
    box->closed = 1;
    return rc;
}

int32_t sdr_sqlite_busy_timeout(void *raw, int32_t ms)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite database is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_busy_timeout(box->db, ms);
    if (rc != SQLITE_OK) set_db_err(box->db, rc);
    return rc;
}

int64_t sdr_sqlite_last_insert_rowid(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL) return 0;
    return (int64_t)sqlite3_last_insert_rowid(box->db);
}

int64_t sdr_sqlite_changes(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL) return 0;
    return (int64_t)sqlite3_changes64(box->db);
}

int64_t sdr_sqlite_total_changes(void *raw)
{
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL) return 0;
    return (int64_t)sqlite3_total_changes64(box->db);
}

int32_t sdr_sqlite_exec_simple(void *raw, const char *sql)
{
    set_err(0, 0, NULL);
    g_last_exec_changes = 0;
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL || sql == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "invalid SQLite database or SQL");
        return SQLITE_MISUSE;
    }
    sqlite3_int64 before_total = sqlite3_total_changes64(box->db);
    char *errmsg = NULL;
    int rc = sqlite3_exec(box->db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        int raw_code = sqlite3_errcode(box->db);
        int ext = sqlite3_extended_errcode(box->db);
        int primary = (raw_code != 0 ? raw_code : rc) & 0xFF;
        const char *fallback = errmsg ? errmsg : sqlite3_errmsg(box->db);
        set_err(primary, ext != 0 ? ext : rc, fallback ? fallback : sqlite3_errstr(rc));
        if (errmsg) sqlite3_free(errmsg);
    } else {
        sqlite3_int64 after_total = sqlite3_total_changes64(box->db);
        g_last_exec_changes = (int64_t)(after_total - before_total);
    }
    return rc;
}

int32_t sdr_sqlite_wal_checkpoint(void *raw)
{
    set_err(0, 0, NULL);
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite database is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_wal_checkpoint_v2(box->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
    if (rc != SQLITE_OK) set_db_err(box->db, rc);
    return rc;
}

int32_t sdr_sqlite_backup_to(void *raw, const char *dst_path)
{
    set_err(0, 0, NULL);
    sdr_sqlite_db_t *box = (sdr_sqlite_db_t *)raw;
    if (box == NULL || box->closed || box->db == NULL || dst_path == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "invalid SQLite database or backup path");
        return SQLITE_MISUSE;
    }
    sqlite3 *dst_db = NULL;
    int rc = sqlite3_open_v2(dst_path, &dst_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, NULL);
    if (rc != SQLITE_OK) {
        set_db_err(dst_db, rc);
        if (dst_db) sqlite3_close_v2(dst_db);
        return rc;
    }
    sqlite3_busy_timeout(dst_db, 5000);
    sqlite3_backup *bk = sqlite3_backup_init(dst_db, "main", box->db, "main");
    if (bk == NULL) {
        set_db_err(dst_db, SQLITE_ERROR);
        sqlite3_close_v2(dst_db);
        return SQLITE_ERROR;
    }
    rc = sqlite3_backup_step(bk, -1);
    int finish_rc = sqlite3_backup_finish(bk);
    if (rc != SQLITE_DONE) {
        set_db_err(dst_db, rc);
        sqlite3_close_v2(dst_db);
        return rc;
    }
    if (finish_rc != SQLITE_OK) {
        set_db_err(dst_db, finish_rc);
        sqlite3_close_v2(dst_db);
        return finish_rc;
    }
    /* Normalize backup to single-file DELETE journal mode so read-only opens never require -shm. */
    sqlite3_exec(dst_db, "PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);
    sqlite3_close_v2(dst_db);
    return SQLITE_OK;
}

static const char *skip_ws_and_comments(const char *p, const char *end)
{
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            p++;
        } else if (c == '-' && (p + 1) < end && p[1] == '-') {
            p += 2;
            while (p < end && *p != '\n') p++;
        } else if (c == '/' && (p + 1) < end && p[1] == '*') {
            p += 2;
            while ((p + 1) < end && !(p[0] == '*' && p[1] == '/')) p++;
            p = ((p + 1) < end) ? (p + 2) : end;
        } else {
            break;
        }
    }
    return p;
}

/* Never calls gc_* inside THR_BLOCKED. Rejects trailing statements after `;`. */
void *sdr_sqlite_prepare_raw(void *raw_db, const char *sql, int32_t sql_len)
{
    set_err(0, 0, NULL);
    sdr_sqlite_db_t *db_box = (sdr_sqlite_db_t *)raw_db;
    if (db_box == NULL || db_box->closed || db_box->db == NULL || sql == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "invalid SQLite database or SQL");
        return NULL;
    }

    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(db_box->db, sql, sql_len, &stmt, &tail);
    if (rc != SQLITE_OK) {
        set_db_err(db_box->db, rc);
        if (stmt != NULL) sqlite3_finalize(stmt);
        return NULL;
    }
    if (stmt == NULL) {
        set_err(SQLITE_ERROR, SQLITE_ERROR, "empty SQL statement in prepare");
        return NULL;
    }
    if (tail != NULL && sql_len >= 0) {
        const char *end = sql + sql_len;
        const char *rem = skip_ws_and_comments(tail, end);
        if (rem < end) {
            sqlite3_finalize(stmt);
            set_err(SQLITE_MISUSE, SQLITE_MISUSE, "multi-statement SQL is not allowed in prepare; use execSimple");
            return NULL;
        }
    }

    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)calloc(1, sizeof(sdr_sqlite_stmt_t));
    if (box == NULL) {
        sqlite3_finalize(stmt);
        set_err(SQLITE_NOMEM, SQLITE_NOMEM, "out of memory allocating statement handle");
        return NULL;
    }
    box->stmt = stmt;
    box->closed = 0;
    return box;
}

/* Must be called via `extern noalloc` in THR_RUNNING state. */
void *sdr_sqlite_adopt_stmt(void *raw)
{
    if (raw == NULL) return gc_foreign_ptr_new(NULL, NULL, 0);
    return gc_foreign_ptr_new(raw, sdr_sqlite_stmt_finalize, 512);
}

int32_t sdr_sqlite_stmt_is_open(void *raw)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    return (box != NULL && !box->closed && box->stmt != NULL) ? 1 : 0;
}

int32_t sdr_sqlite_stmt_close(void *raw)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed) return 0;
    int rc = SQLITE_OK;
    if (box->stmt != NULL) {
        rc = sqlite3_finalize(box->stmt);
        box->stmt = NULL;
    }
    box->closed = 1;
    return rc;
}

int32_t sdr_sqlite_stmt_reset(void *raw)
{
    set_err(0, 0, NULL);
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_reset(box->stmt);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_stmt_clear_bindings(void *raw)
{
    set_err(0, 0, NULL);
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_clear_bindings(box->stmt);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_bind_param_count(void *raw)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return 0;
    return sqlite3_bind_parameter_count(box->stmt);
}

int32_t sdr_sqlite_bind_param_index(void *raw, const char *name)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL || name == NULL) return 0;
    return sqlite3_bind_parameter_index(box->stmt, name);
}

int32_t sdr_sqlite_bind_null(void *raw, int32_t idx)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_bind_null(box->stmt, idx);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_bind_i64(void *raw, int32_t idx, int64_t val)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_bind_int64(box->stmt, idx, (sqlite3_int64)val);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_bind_f64(void *raw, int32_t idx, double val)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_bind_double(box->stmt, idx, val);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_bind_text(void *raw, int32_t idx, const char *s, int32_t len)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    const char *ptr = s != NULL ? s : "";
    int rc = sqlite3_bind_text(box->stmt, idx, ptr, len, SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

int32_t sdr_sqlite_bind_blob(void *raw, int32_t idx, const void *ptr, int32_t len)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return SQLITE_MISUSE;
    }
    int rc;
    if (len <= 0 || ptr == NULL) {
        rc = sqlite3_bind_blob(box->stmt, idx, "", 0, SQLITE_STATIC);
    } else {
        rc = sqlite3_bind_blob(box->stmt, idx, ptr, len, SQLITE_TRANSIENT);
    }
    if (rc != SQLITE_OK) set_db_err(sqlite3_db_handle(box->stmt), rc);
    return rc;
}

/* Returns: 1 = SQLITE_ROW, 0 = SQLITE_DONE, -1 = error */
int32_t sdr_sqlite_step(void *raw)
{
    set_err(0, 0, NULL);
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) {
        set_err(SQLITE_MISUSE, SQLITE_MISUSE, "SQLite statement is closed");
        return -1;
    }
    int rc = sqlite3_step(box->stmt);
    if (rc == SQLITE_ROW) return 1;
    if (rc == SQLITE_DONE) return 0;
    set_db_err(sqlite3_db_handle(box->stmt), rc);
    return -1;
}

int32_t sdr_sqlite_col_count(void *raw)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return 0;
    return sqlite3_column_count(box->stmt);
}

const char *sdr_sqlite_col_name(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return "";
    const char *nm = sqlite3_column_name(box->stmt, col);
    return nm != NULL ? nm : "";
}

/* SQLite column types: 1=INTEGER, 2=FLOAT, 3=TEXT, 4=BLOB, 5=NULL */
int32_t sdr_sqlite_col_type(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return SQLITE_NULL;
    return sqlite3_column_type(box->stmt, col);
}

int64_t sdr_sqlite_col_i64(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return 0;
    return (int64_t)sqlite3_column_int64(box->stmt, col);
}

double sdr_sqlite_col_f64(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return 0.0;
    return sqlite3_column_double(box->stmt, col);
}

int32_t sdr_sqlite_col_bytes(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return 0;
    return sqlite3_column_bytes(box->stmt, col);
}

const void *sdr_sqlite_col_text_ptr(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return NULL;
    return (const void *)sqlite3_column_text(box->stmt, col);
}

const void *sdr_sqlite_col_blob_ptr(void *raw, int32_t col)
{
    sdr_sqlite_stmt_t *box = (sdr_sqlite_stmt_t *)raw;
    if (box == NULL || box->closed || box->stmt == NULL) return NULL;
    return sqlite3_column_blob(box->stmt, col);
}
