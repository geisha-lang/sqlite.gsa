# AGENTS.md — Maintenance & PR Rules (`sqlite.gsa`)

Native SQLite3 bindings for Geisha (`sqlite`), implementing `sql.conn.SqlConn` over a thin C11 shim (`native/gs_sqlite.c`) and system `libsqlite3`.

## Engineering Rules & Verification

- Keep `native/gs_sqlite.c` self-contained with forward-declared `gc_foreign_ptr_new`. Blocking SQLite calls (`gs_sqlite_open_raw`, `gs_sqlite_prepare_raw`) must NOT call `gc_*` directly; adopt raw pointers into `ForeignPtr` via `extern noalloc` (`gs_sqlite_adopt_db` / `gs_sqlite_adopt_stmt`) in `THR_RUNNING` state so STW GC never races.
- Always use `SQLITE_TRANSIENT` when binding Geisha `String` or `Ptr` BLOB buffers. On `native`, Geisha `String` / `SqlText` carries NUL-free UTF-8 text (C `@strlen`-terminated; `c_col_bytes` bounds exact UTF-8 byte length on reads), while binary or `\0`-containing data must use `SqlBytes` / `SqlBlob`.
- Keep `geisha.toml` cross-platform: `os = "macos"` (`-lsqlite3`), `os = "linux"` (`pkg_config = "sqlite3"`), and `[target.ios]` (`-lsqlite3`).
- Verify before finishing:
  ```sh
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha check
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha doc sqlite >/dev/null
  MACOSX_DEPLOYMENT_TARGET=14.0 geisha test
  MACOSX_DEPLOYMENT_TARGET=14.0 GEISHA_GC_HEAP_WORDS=4096 geisha test
  ```
