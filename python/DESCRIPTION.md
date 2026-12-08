# sqlite-ngt

NGT vector search for SQLite, as a loadable extension:
`CREATE VIRTUAL TABLE items USING ngt(dim=100)` and go — ANNG/SNNG/ONNG/OSNNG
graphs, `optimize=1`, batch KNN and epsilon search, all in plain SQL.

This wheel bundles one prebuilt extension binary for the platform in the
wheel tag.  Load it into any SQLite connection that can load extensions:

```python
import apsw, sqlite_ngt        # pip install sqlite-ngt[apsw] brings apsw in

conn = apsw.Connection("app.db")
sqlite_ngt.load(conn)

cur = conn.cursor()
cur.execute("CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)")
# vectors are JSON-array text or raw float32 blobs
cur.execute("INSERT INTO items(rowid, vec) VALUES (?, ?)", (1, "[0.1, 0.2, ...]"))
rows = cur.execute("SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')",
                   ("[0.1, 0.2, ...]",)).fetchall()
```

The stdlib `sqlite3` module works the same way when it supports extension
loading (`conn.enable_load_extension(True)`); self-built Pythons (e.g. pyenv
without libsqlite3-dev) often do not.  `pip install sqlite-ngt[apsw]`
installs the apsw driver alongside — apsw bundles its own SQLite, so it
always supports extension loading.

Wheel contents: Python glue only (Apache-2.0 for the bundled NGT library,
see ngt/LICENSE in the source repository); on Linux the runtime libraries
(openblas etc.) are vendored into the wheel.
