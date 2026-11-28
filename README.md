# sqlite.gsa

Native SQLite3 bindings for Geisha (`sqlite` v0.1.0), implementing `sql.conn.SqlConn` via a thin GC-safe C11 shim (`native/gs_sqlite.c`) linked against system `libsqlite3` (`macOS` / `iOS` SDK built-in, `Linux` via `pkg-config sqlite3`).

## Highlights

- **GC-safe `ForeignPtr` handles**: `Db` and `Stmt` are backed by `gc_foreign_ptr_new` with `sqlite3_close_v2` / `sqlite3_finalize` finalizers, idempotent `closeDb`/`closeStmt`, and scoped `withDb` / `withMemoryDb` / `withStmt` helpers.
- **Full `sql.conn.SqlConn` integration**: works seamlessly with `withTx`, `queryAs`, `queryOne`, `queryOneOpt`, `execNamed`, `queryNamed`, `RowDecoder`, `Generic`-derived `ToRow` (`insertRow`, `upsertRow`), `sql.dsl`, and `sql.migrate`.
- **SQLite-native powers**: WAL mode & `busy_timeout` defaults, nested `withSavepoint`, online `backupTo`, `walCheckpoint`, `lastInsertRowId` / `changes`, binary-safe `BLOB` (`SqlBytes`), streaming `queryFold` / `foldStmt`, and columnar bulk extractors (`queryColFloatArray`, `queryColInt64Array`, `queryColStrArray`).

## Example

```geisha
use sqlite.{
    withMemoryDb, withTx, execSimple, insertRow, queryNamed,
    ToRow, RowDecoder, (|>), succeed, col, colOpt, i64, text, float, (:=)
}

data Order : ToRow {
    id: Int64,
    sym: String,
    qty: Float,
    note: Option String,
}

let dec = succeed((id) -> (sym) -> (qty) -> (note) -> Order {
        id: id, sym: sym, qty: qty, note: note
    })
    |> col("id", i64)
    |> col("sym", text)
    |> col("qty", float)
    |> colOpt("note", text);

withMemoryDb((db) -> {
    execSimple(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, sym TEXT, qty REAL, note TEXT)")?;
    withTx(db, () -> {
        let _ = insertRow(db, "orders", Order { id: intToI64(1), sym: "BTC", qty: 2.0, note: None })?;
        Ok(())
    })?;
    queryNamed(db, "SELECT * FROM orders WHERE sym = :sym", ["sym" := "BTC"], dec)
})
```

## Verification

```sh
MACOSX_DEPLOYMENT_TARGET=14.0 geisha check
MACOSX_DEPLOYMENT_TARGET=14.0 geisha doc sqlite >/dev/null
MACOSX_DEPLOYMENT_TARGET=14.0 geisha test
MACOSX_DEPLOYMENT_TARGET=14.0 GEISHA_GC_HEAP_WORDS=4096 geisha test
```
