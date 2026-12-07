# sqlite-ngt (Node.js)

NGT vector search for SQLite as a loadable extension:
`CREATE VIRTUAL TABLE items USING ngt(dim=100)` and go — ANNG/SNNG/ONNG/OSNNG
graphs, `optimize=1`, batch KNN and epsilon search, all in plain SQL.

This package bundles the prebuilt extension binaries for all supported
platforms (Linux x86_64 / aarch64, macOS Apple Silicon) and loads the one
matching the running platform.  Load it into any SQLite handle that can
load extensions:

```js
const { load, version } = require('sqlite-ngt');
const Database = require('better-sqlite3');   // npm i better-sqlite3

const db = load(new Database('app.db'));
console.log(version(db));                     // sqlite-ngt 0.0.0 (NGT 2.9.2)

db.exec('CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)');
db.prepare('INSERT INTO items(rowid, vec) VALUES (?, ?)').run(1, vec);

const rows = db.prepare(
  "SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')"
).all(vec);
```

The built-in `node:sqlite` (Node >= 22.13, extension loading must be
allowed at creation time: `new DatabaseSync('app.db', { allowExtension:
true })`) works the same way.

Vectors are JSON-array text (`'[0.1, 0.2]'`) or raw float32 `Buffer`s.
Scalar helpers are registered on load: `ngt_distance`, `ngt_normalize`,
`ngt_to_blob`, `ngt_to_text`, `ngt_dim`.

Package contents: a thin JS loader plus the extension binaries for every
supported platform; for the Linux binaries the runtime library (libgomp)
is vendored alongside them, on macOS `brew install libomp` is required on
the target machine.  Windows is not supported (the extension uses POSIX
APIs).
