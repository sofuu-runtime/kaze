/* kaze_ext_sqlite.c -- opt-in SQLite bridge (Plan 36 E2).
 * Parameterized queries only for untrusted data. sqlite_exec is for trusted
 * DDL/PRAGMA/transaction strings. WAL, busy_timeout, foreign_keys are applied
 * on every open. Handles are reuse-safe. */
#include "kaze_ext_sqlite.h"
#include "kaze_ext_abi.h"

#include <math.h>
#ifdef KAZE_SQLITE_AMALGAMATION
#include "sqlite3.h"
#else
#include <sqlite3.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KZ_SQL_MAX_DB    64
#define KZ_SQL_MAX_STMT  256
#define KZ_SQL_TAG_DB    0x11u
#define KZ_SQL_TAG_STMT  0x12u
#define KZ_SQL_MAX_ROWS  10000
#define KZ_SQL_MAX_COLS  256
#define KZ_SQL_MAX_SQL   (1u * 1024u * 1024u)

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_dbs[KZ_SQL_MAX_DB];
static KzExtSlot g_stmts[KZ_SQL_MAX_STMT];
static uint32_t g_next_db = 1;
static uint32_t g_next_stmt = 1;
static char g_last_err[512];

static void sql_set_err(const char *msg)
{
    snprintf(g_last_err, sizeof g_last_err, "%s", msg ? msg : "");
}

static int sql_text_ok(KzKirVal v, const char **out, size_t *n)
{
    const char *s = kz_kir_as_cstr(v);
    int64_t len;
    if (s == NULL) s = "";
    len = kz_kir_as_i64(kz_kir_len(v));
    if (len < 0) len = 0;
    if ((size_t)len > KZ_SQL_MAX_SQL) {
        sql_set_err("sql too large");
        return 0;
    }
    if (kz_ext_bytes_have_nul(s, (size_t)len)) {
        sql_set_err("nul byte");
        return 0;
    }
    *out = s;
    *n = (size_t)len;
    return 1;
}

static sqlite3 *sql_db(KzKirVal v)
{
    return (sqlite3 *)kz_ext_slot_get(g_dbs, KZ_SQL_MAX_DB, KZ_SQL_TAG_DB, kz_kir_as_i64(v));
}

static sqlite3_stmt *sql_stmt(KzKirVal v)
{
    return (sqlite3_stmt *)kz_ext_slot_get(g_stmts, KZ_SQL_MAX_STMT, KZ_SQL_TAG_STMT, kz_kir_as_i64(v));
}

static void sql_apply_pragmas(sqlite3 *db)
{
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
}

static int64_t sql_open_flags(const char *path, int flags)
{
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, flags, NULL);
    int64_t h;
    if (rc != SQLITE_OK || db == NULL) {
        sql_set_err(db ? sqlite3_errmsg(db) : "open failed");
        if (db) sqlite3_close(db);
        kz_ext_recover("E_EXT_SQLITE_OPEN");
        return 0;
    }
    sql_apply_pragmas(db);
    h = kz_ext_slot_put(g_dbs, KZ_SQL_MAX_DB, &g_next_db, KZ_SQL_TAG_DB, db);
    if (h == 0) {
        sqlite3_close(db);
        kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        return 0;
    }
    sql_set_err("");
    return h;
}

static KzKirVal sql_col_val(sqlite3_stmt *st, int col)
{
    int t = sqlite3_column_type(st, col);
    if (t == SQLITE_INTEGER) return kz_kir_i64(sqlite3_column_int64(st, col));
    if (t == SQLITE_FLOAT) return kz_kir_f64(sqlite3_column_double(st, col));
    if (t == SQLITE_NULL) return KZ_KIR_TAG_UNIT;
    if (t == SQLITE_BLOB) {
        const void *p = sqlite3_column_blob(st, col);
        int n = sqlite3_column_bytes(st, col);
        KzKirVal vec = kz_kir_vec_new(n);
        int i;
        const unsigned char *b = (const unsigned char *)p;
        for (i = 0; i < n; i++) kz_kir_vec_push(vec, kz_kir_i64(b ? b[i] : 0));
        return vec;
    }
    {
        const unsigned char *txt = sqlite3_column_text(st, col);
        int n = sqlite3_column_bytes(st, col);
        return kz_kir_str_n(txt ? (const char *)txt : "", (size_t)n);
    }
}

static int sql_bind_list(sqlite3_stmt *st, KzKirVal params)
{
    int64_t n, i;
    if (kz_kir_kind_of(params) != KZ_KIR_VEC) return 1;
    n = kz_kir_as_i64(kz_kir_len(params));
    if (n > 999) return 0;
    for (i = 0; i < n; i++) {
        KzKirVal v = kz_kir_index_get(params, kz_kir_i64(i), 0);
        int idx = (int)(i + 1);
        int rc;
        if (kz_kir_kind_of(v) == KZ_KIR_UNIT) rc = sqlite3_bind_null(st, idx);
        else if (kz_kir_kind_of(v) == KZ_KIR_STR) {
            const char *s = kz_kir_as_cstr(v);
            rc = sqlite3_bind_text(st, idx, s, -1, SQLITE_TRANSIENT);
        } else if (kz_kir_kind_of(v) == KZ_KIR_VEC) {
            int64_t m = kz_kir_as_i64(kz_kir_len(v));
            unsigned char *buf;
            int64_t k;
            if (m < 0 || m > (1 << 24)) return 0;
            buf = (unsigned char *)malloc((size_t)(m ? m : 1));
            if (buf == NULL) return 0;
            for (k = 0; k < m; k++) {
                buf[k] = (unsigned char)kz_kir_as_i64(kz_kir_index_get(v, kz_kir_i64(k), 0));
            }
            rc = sqlite3_bind_blob(st, idx, buf, (int)m, free);
        } else if (kz_kir_kind_of(v) == KZ_KIR_F64) {
            rc = sqlite3_bind_double(st, idx, kz_kir_as_f64(v));
        } else {
            rc = sqlite3_bind_int64(st, idx, kz_kir_as_i64(v));
        }
        if (rc != SQLITE_OK) return 0;
    }
    return 1;
}

static void sqlite_shutdown(void)
{
    uint32_t i;
    for (i = 1; i < KZ_SQL_MAX_STMT; i++) {
        if (g_stmts[i].ptr) {
            sqlite3_finalize((sqlite3_stmt *)g_stmts[i].ptr);
            g_stmts[i].ptr = NULL;
        }
    }
    for (i = 1; i < KZ_SQL_MAX_DB; i++) {
        if (g_dbs[i].ptr) {
            sqlite3_close((sqlite3 *)g_dbs[i].ptr);
            g_dbs[i].ptr = NULL;
        }
    }
}

static int sqlite_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (name == NULL || strncmp(name, "sqlite_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("storage");

    if (strcmp(name, "sqlite_open") == 0 && nargs >= 1) {
        const char *path; size_t n;
        if (!sql_text_ok(args[0], &path, &n) || path[0] == 0) {
            kz_ext_recover("E_EXT_SQLITE_PATH");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(sql_open_flags(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE));
        return 1;
    }
    if (strcmp(name, "sqlite_open_ro") == 0 && nargs >= 1) {
        const char *path; size_t n;
        if (!sql_text_ok(args[0], &path, &n) || path[0] == 0) {
            kz_ext_recover("E_EXT_SQLITE_PATH");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(sql_open_flags(path, SQLITE_OPEN_READONLY));
        return 1;
    }
    if (strcmp(name, "sqlite_open_memory") == 0) {
        *out = kz_kir_i64(sql_open_flags(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE));
        return 1;
    }
    if (strcmp(name, "sqlite_close") == 0 && nargs >= 1) {
        sqlite3 *db = (sqlite3 *)kz_ext_slot_close(g_dbs, KZ_SQL_MAX_DB, KZ_SQL_TAG_DB, kz_kir_as_i64(args[0]));
        if (db == NULL) {
            kz_ext_recover("E_EXT_SQLITE_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        sqlite3_close(db);
        *out = kz_kir_bool(1);
        return 1;
    }
    if ((strcmp(name, "sqlite_exec") == 0 || strcmp(name, "sqlite_exec_ddl") == 0) && nargs >= 2) {
        sqlite3 *db = sql_db(args[0]);
        const char *sql; size_t n;
        char *errmsg = NULL;
        int rc;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (!sql_text_ok(args[1], &sql, &n)) { kz_ext_recover("E_EXT_SQLITE_SQL"); *out = kz_kir_bool(0); return 1; }
        rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
        if (rc != SQLITE_OK) {
            sql_set_err(errmsg ? errmsg : sqlite3_errmsg(db));
            sqlite3_free(errmsg);
            kz_ext_recover("E_EXT_SQLITE_EXEC");
            *out = kz_kir_bool(0);
            return 1;
        }
        sql_set_err("");
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sqlite_prepare") == 0 && nargs >= 2) {
        sqlite3 *db = sql_db(args[0]);
        const char *sql; size_t n;
        sqlite3_stmt *st = NULL;
        int64_t h;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_i64(0); return 1; }
        if (!sql_text_ok(args[1], &sql, &n)) { kz_ext_recover("E_EXT_SQLITE_SQL"); *out = kz_kir_i64(0); return 1; }
        if (sqlite3_prepare_v2(db, sql, (int)n, &st, NULL) != SQLITE_OK || st == NULL) {
            sql_set_err(sqlite3_errmsg(db));
            kz_ext_recover("E_EXT_SQLITE_PREPARE");
            *out = kz_kir_i64(0);
            return 1;
        }
        h = kz_ext_slot_put(g_stmts, KZ_SQL_MAX_STMT, &g_next_stmt, KZ_SQL_TAG_STMT, st);
        if (h == 0) { sqlite3_finalize(st); kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "sqlite_bind_int") == 0 && nargs >= 3) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_bind_int64(st, (int)kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2])) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_bind_num") == 0 && nargs >= 3) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_bind_double(st, (int)kz_kir_as_i64(args[1]), kz_kir_as_f64(args[2])) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_bind_text") == 0 && nargs >= 3) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        const char *s; size_t n;
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (!sql_text_ok(args[2], &s, &n)) { kz_ext_recover("E_EXT_SQLITE_SQL"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_bind_text(st, (int)kz_kir_as_i64(args[1]), s, (int)n, SQLITE_TRANSIENT) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_bind_blob") == 0 && nargs >= 3) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        int64_t m, k;
        unsigned char *buf;
        int rc;
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (kz_kir_kind_of(args[2]) != KZ_KIR_VEC) { kz_ext_recover("E_EXT_SQLITE_BIND"); *out = kz_kir_bool(0); return 1; }
        m = kz_kir_as_i64(kz_kir_len(args[2]));
        if (m < 0 || m > (1 << 24)) { kz_ext_recover("E_EXT_SQLITE_BIND"); *out = kz_kir_bool(0); return 1; }
        buf = (unsigned char *)malloc((size_t)(m ? m : 1));
        if (!buf) { kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = kz_kir_bool(0); return 1; }
        for (k = 0; k < m; k++) buf[k] = (unsigned char)kz_kir_as_i64(kz_kir_index_get(args[2], kz_kir_i64(k), 0));
        rc = sqlite3_bind_blob(st, (int)kz_kir_as_i64(args[1]), buf, (int)m, free);
        *out = kz_kir_bool(rc == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_bind_null") == 0 && nargs >= 2) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_bind_null(st, (int)kz_kir_as_i64(args[1])) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_step") == 0 && nargs >= 1) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        int rc;
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_i64(-1); return 1; }
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) *out = kz_kir_i64(1);
        else if (rc == SQLITE_DONE) *out = kz_kir_i64(0);
        else {
            sql_set_err(sqlite3_errmsg(sqlite3_db_handle(st)));
            kz_ext_recover("E_EXT_SQLITE_STEP");
            *out = kz_kir_i64(-1);
        }
        return 1;
    }
    if (strcmp(name, "sqlite_column_count") == 0 && nargs >= 1) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(sqlite3_column_count(st));
        return 1;
    }
    if ((strcmp(name, "sqlite_column_int") == 0 || strcmp(name, "sqlite_column_num") == 0 ||
         strcmp(name, "sqlite_column_text") == 0 || strcmp(name, "sqlite_column_blob") == 0 ||
         strcmp(name, "sqlite_column") == 0) && nargs >= 2) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        int col = (int)kz_kir_as_i64(args[1]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = KZ_KIR_TAG_UNIT; return 1; }
        if (col < 0 || col >= sqlite3_column_count(st) || col >= KZ_SQL_MAX_COLS) {
            kz_ext_recover("E_EXT_SQLITE_COLUMN");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        if (strcmp(name, "sqlite_column_int") == 0) *out = kz_kir_i64(sqlite3_column_int64(st, col));
        else if (strcmp(name, "sqlite_column_num") == 0) *out = kz_kir_f64(sqlite3_column_double(st, col));
        else if (strcmp(name, "sqlite_column_text") == 0) {
            const unsigned char *txt = sqlite3_column_text(st, col);
            int n = sqlite3_column_bytes(st, col);
            *out = kz_kir_str_n(txt ? (const char *)txt : "", (size_t)n);
        } else *out = sql_col_val(st, col);
        return 1;
    }
    if (strcmp(name, "sqlite_reset") == 0 && nargs >= 1) {
        sqlite3_stmt *st = sql_stmt(args[0]);
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_reset(st) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_finalize") == 0 && nargs >= 1) {
        sqlite3_stmt *st = (sqlite3_stmt *)kz_ext_slot_close(g_stmts, KZ_SQL_MAX_STMT, KZ_SQL_TAG_STMT, kz_kir_as_i64(args[0]));
        if (st == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        sqlite3_finalize(st);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sqlite_query_all") == 0 && nargs >= 4) {
        sqlite3 *db = sql_db(args[0]);
        const char *sql; size_t n;
        sqlite3_stmt *st = NULL;
        int64_t max_rows = kz_kir_as_i64(args[3]);
        KzKirVal rows;
        int cols, rc, seen = 0;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_vec_new(0); return 1; }
        if (!sql_text_ok(args[1], &sql, &n)) { kz_ext_recover("E_EXT_SQLITE_SQL"); *out = kz_kir_vec_new(0); return 1; }
        if (max_rows <= 0 || max_rows > KZ_SQL_MAX_ROWS) max_rows = KZ_SQL_MAX_ROWS;
        if (sqlite3_prepare_v2(db, sql, (int)n, &st, NULL) != SQLITE_OK || st == NULL) {
            sql_set_err(sqlite3_errmsg(db));
            kz_ext_recover("E_EXT_SQLITE_PREPARE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (!sql_bind_list(st, args[2])) {
            sqlite3_finalize(st);
            kz_ext_recover("E_EXT_SQLITE_BIND");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        cols = sqlite3_column_count(st);
        if (cols > KZ_SQL_MAX_COLS) {
            sqlite3_finalize(st);
            kz_ext_recover("E_EXT_SQLITE_COLUMN");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        rows = kz_kir_vec_new(0);
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            KzKirVal rec_keys_vals_keys;
            const char **keys;
            KzKirVal *vals;
            int c;
            if (seen >= max_rows) {
                sqlite3_finalize(st);
                kz_ext_recover("E_EXT_SQLITE_LIMIT");
                *out = rows;
                return 1;
            }
            keys = (const char **)malloc((size_t)cols * sizeof(char *));
            vals = (KzKirVal *)malloc((size_t)cols * sizeof(KzKirVal));
            if (!keys || !vals) {
                free(keys); free(vals); sqlite3_finalize(st);
                kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
                *out = rows;
                return 1;
            }
            for (c = 0; c < cols; c++) {
                keys[c] = sqlite3_column_name(st, c);
                vals[c] = sql_col_val(st, c);
            }
            rec_keys_vals_keys = kz_kir_record_new("SqlRow", cols, keys, vals);
            free(keys); free(vals);
            kz_kir_vec_push(rows, rec_keys_vals_keys);
            seen++;
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            sql_set_err(sqlite3_errmsg(db));
            kz_ext_recover("E_EXT_SQLITE_STEP");
        }
        *out = rows;
        return 1;
    }
    if (strcmp(name, "sqlite_enable_wal") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_set_busy_timeout") == 0 && nargs >= 2) {
        sqlite3 *db = sql_db(args[0]);
        int ms = (int)kz_kir_as_i64(args[1]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (ms < 0) ms = 0;
        *out = kz_kir_bool(sqlite3_busy_timeout(db, ms) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_enable_foreign_keys") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_begin") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_commit") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_rollback") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL) == SQLITE_OK);
        return 1;
    }
    if (strcmp(name, "sqlite_last_error") == 0) {
        *out = kz_kir_str(g_last_err);
        return 1;
    }
    if (strcmp(name, "sqlite_changes") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(sqlite3_changes(db));
        return 1;
    }
    if (strcmp(name, "sqlite_last_insert_rowid") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(sqlite3_last_insert_rowid(db));
        return 1;
    }
    if (strcmp(name, "sqlite_migrate") == 0 && nargs >= 2) {
        sqlite3 *db = sql_db(args[0]);
        const char *sql; size_t n;
        char *err = NULL;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (!sql_text_ok(args[1], &sql, &n)) { kz_ext_recover("E_EXT_SQLITE_SQL"); *out = kz_kir_bool(0); return 1; }
        if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
            snprintf(g_last_err, sizeof g_last_err, "%s", err ? err : "migrate failed");
            sqlite3_free(err);
            kz_ext_recover("E_EXT_SQLITE_MIGRATE");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sqlite_vacuum") == 0 && nargs >= 1) {
        sqlite3 *db = sql_db(args[0]);
        char *err = NULL;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (sqlite3_exec(db, "VACUUM", NULL, NULL, &err) != SQLITE_OK) {
            snprintf(g_last_err, sizeof g_last_err, "%s", err ? err : "vacuum failed");
            sqlite3_free(err);
            kz_ext_recover("E_EXT_SQLITE_VACUUM");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sqlite_backup") == 0 && nargs >= 2) {
        sqlite3 *db = sql_db(args[0]);
        const char *path; size_t n;
        sqlite3 *dst = NULL;
        sqlite3_backup *bk;
        if (db == NULL) { kz_ext_recover("E_EXT_SQLITE_HANDLE"); *out = kz_kir_bool(0); return 1; }
        if (!sql_text_ok(args[1], &path, &n) || path[0] == 0) { kz_ext_recover("E_EXT_SQLITE_PATH"); *out = kz_kir_bool(0); return 1; }
        if (sqlite3_open(path, &dst) != SQLITE_OK) {
            if (dst) sqlite3_close(dst);
            kz_ext_recover("E_EXT_SQLITE_BACKUP");
            *out = kz_kir_bool(0);
            return 1;
        }
        bk = sqlite3_backup_init(dst, "main", db, "main");
        if (bk == NULL || sqlite3_backup_step(bk, -1) != SQLITE_DONE) {
            if (bk) sqlite3_backup_finish(bk);
            sqlite3_close(dst);
            kz_ext_recover("E_EXT_SQLITE_BACKUP");
            *out = kz_kir_bool(0);
            return 1;
        }
        sqlite3_backup_finish(bk);
        sqlite3_close(dst);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sqlite_cosine_blob") == 0 && nargs >= 2) {
        /* Blobs arrive as byte lists of little-endian f32 values. */
        int64_t na, nb, n, i;
        double dot = 0, aa = 0, bb = 0;
        if (kz_kir_kind_of(args[0]) != KZ_KIR_VEC || kz_kir_kind_of(args[1]) != KZ_KIR_VEC) {
            *out = kz_kir_f64(0);
            return 1;
        }
        na = kz_kir_as_i64(kz_kir_len(args[0]));
        nb = kz_kir_as_i64(kz_kir_len(args[1]));
        n = na < nb ? na : nb;
        n -= n % 4;
        for (i = 0; i < n; i += 4) {
            unsigned char ba[4], bbte[4];
            float fa, fb;
            int k;
            for (k = 0; k < 4; k++) {
                ba[k] = (unsigned char)kz_kir_as_i64(kz_kir_index_get(args[0], kz_kir_i64(i + k), 0));
                bbte[k] = (unsigned char)kz_kir_as_i64(kz_kir_index_get(args[1], kz_kir_i64(i + k), 0));
            }
            memcpy(&fa, ba, 4);
            memcpy(&fb, bbte, 4);
            dot += (double)fa * (double)fb;
            aa += (double)fa * (double)fa;
            bb += (double)fb * (double)fb;
        }
        if (aa <= 0 || bb <= 0) *out = kz_kir_f64(0);
        else {
            double c = dot / (sqrt(aa) * sqrt(bb));
            if (c > 1) c = 1;
            if (c < -1) c = -1;
            *out = kz_kir_f64(c);
        }
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

void kz_ext_register_sqlite(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "sqlite";
    d.required_cap = "storage";
    d.dispatch = sqlite_dispatch;
    d.shutdown = sqlite_shutdown;
    kz_ext_register(&d);
}
