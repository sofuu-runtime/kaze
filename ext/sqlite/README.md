# kaze-sqlite (Plan 36 E2)

Opt-in SQLite persistence. Links system `libsqlite3` by default. An amalgamation
build is available when `ext/sqlite/vendor/sqlite3.c` is already present; this
package never downloads it.

Capability: `needs: storage`. Missing grant fails closed (`exit 70`).

Rules:
- Untrusted data goes through `sqlite_prepare` + `sqlite_bind_*` only.
- `sqlite_exec` / `sqlite_exec_ddl` are for trusted DDL / PRAGMA / transaction strings.
- Opens set WAL, `busy_timeout=5000`, and `foreign_keys=ON`. Helpers `sqlite_enable_wal`, `sqlite_set_busy_timeout`, and `sqlite_enable_foreign_keys` re-apply those settings explicitly.
- SQL strings and file paths that contain a NUL byte are refused.
- Result rows and columns are bounded; handles are finalized on close and in
  extension shutdown.

`KAZE_SQLITE_AMALGAMATION=1` compiles a local amalgamation when vendored.
