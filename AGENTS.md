# AGENTS.md — Maintenance & PR Rules (`sqlite.gsa`)

Native SQLite3 bindings for Geisha (`sqlite`), implementing `sql.conn.SqlConn` over a thin C11 shim (`native/gs_sqlite.c`) and system `libsqlite3`.

## Engineering Rules & Verification

- Keep `native/gs_sqlite.c` self-contained with forward-declared `gc_foreign_ptr_new` so `Db` and `Stmt` are deterministic on `closeDb`/`closeStmt` and safe under GC finalization (`sqlite3_close_v2` / `sqlite3_finalize`).
- Always use `SQLITE_TRANSIENT` when binding Geisha `String` or `Ptr` BLOB buffers, and pass explicit byte lengths (`strLen` / `c_col_bytes`) so embedded NUL bytes and UTF-8 lengths stay exact.
- Keep `geisha.toml` cross-platform: `os = "macos"` (`-lsqlite3`), `os = "linux"` (`pkg_config = "sqlite3"`), and `[target.ios]` (`-lsqlite3`).
- Verify before finishing:
  ```sh
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha check
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha doc sqlite >/dev/null
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha test
  MACOSX_DEPLOYMENT_TARGET=14.0 GEISHA_GC_HEAP_WORDS=4096 geisha test
  ```
