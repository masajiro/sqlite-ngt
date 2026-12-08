# sqlite-ngt

NGT (Neighborhood Graph and Tree for searching) embedded into SQLite as a
loadable extension.  Vector data lives in an ordinary SQLite table; similarity search
is a plain SQL query:

```sql
CREATE VIRTUAL TABLE items USING ngt(dim=3, distance='l2');
INSERT INTO items(rowid, vec) VALUES(1, '[0.1, 0.2, 0.3]');
SELECT rowid, distance FROM items
 WHERE items MATCH '[0.1, 0.2, 0.3]' ORDER BY distance LIMIT 10;
```

## Features

- Virtual table module `ngt` + scalar functions (`ngt_version`,
  `ngt_distance`, `ngt_normalize`, `ngt_to_blob`, `ngt_to_text`, `ngt_dim`).
- K-nearest-neighbour search through `MATCH`, with `LIMIT`/`OFFSET` and an
  explicit `k` hidden column.
- vec1-compatible table-valued-function form: `FROM items(:vec, '{K: 10}')`.
- 7 distance metrics: `l2` (default), `l1`, `angle`, `cosine`,
  `normalized-angle`, `normalized-cosine`, `normalized-l2`.
- Vectors are stored as ordinary SQLite values (JSON-ish text `'[1, 2, 3]'`
  or a blob of `dim` native-endian float32 values), so the data survives
  `VACUUM`, backup, `.dump`, etc.
- Full transactional behaviour: savepoints, `ROLLBACK`, statement aborts.
  The shadow table is the source of truth; the in-memory graph is rebuilt
  from it after any rollback.
- Built graphs are persisted in the database (`<name>_index` shadow table),
  so a reopened connection skips the rebuild.
- `ALTER TABLE ... RENAME TO` and `DROP TABLE` are supported.

## Install

CI builds Python wheels with the prebuilt extension for Linux (x86_64,
aarch64) and macOS (arm64) for each `v*` tag (the wheels are attached to
the GitHub Release and published to PyPI):

```sh
pip install sqlite-ngt[apsw]     # from PyPI: apsw installed alongside
pip install apsw sqlite_ngt-<version>-<platform>.whl   # or a release wheel
```

```python
import apsw, sqlite_ngt

conn = apsw.Connection("app.db")
sqlite_ngt.load(conn)                 # loads the bundled ngt.so

cur = conn.cursor()
cur.execute("CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)")
cur.execute("INSERT INTO items(rowid, vec) VALUES (?, ?)", (1, "[0.1, 0.2, ...]"))
rows = cur.execute("SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')",
                   ("[0.1, 0.2, ...]",)).fetchall()
```

Vectors are JSON-array text or raw float32 blobs.  Linux wheels vendor their
runtime library (libgomp); the macOS wheel expects `brew install libomp` on
the target machine.  The x86_64 builds (wheel and bare binary) require an
AVX2-capable CPU — Intel Haswell, 2013, or newer.  Releases also carry
the bare extension binaries (`ngt-linux-*.so`, `ngt-macos-*.dylib`) for use
without Python — those need the OpenMP runtime and the entry point passed
explicitly (see the release notes).

### Node.js

The release tarball `sqlite-ngt-<version>.tgz` is an npm package with the
same loader pattern (works with better-sqlite3 and the built-in
`node:sqlite`; not on the npm registry yet).  It bundles the prebuilt
extension for every supported platform — Linux x86_64/aarch64 and macOS
Apple Silicon — and the loader picks the one matching the running
platform:

```sh
npm install ./sqlite-ngt-<version>.tgz better-sqlite3
```

```js
const { load, version } = require('sqlite-ngt');
const db = load(new (require('better-sqlite3'))('app.db'));
version(db);                      // sqlite-ngt x.y.z (NGT ...)

db.exec('CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)');
const rows = db.prepare("SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')")
  .all(vec);                      // JSON text or float32 Buffer
```

With `node:sqlite`, create the connection as `new DatabaseSync(path,
{ allowExtension: true })`.  Linux tarballs vendor their runtime library
(libgomp); macOS needs `brew install libomp`.  Windows is not supported.

### Standalone CLI

The release assets also carry `sqlite-ngt-cli-<platform>` (Linux
x86_64/aarch64, macOS Apple Silicon): a standard sqlite3 shell with this
extension built in.  There is no `.load`, no OpenMP runtime to install,
and no requirement that the host SQLite can load extensions — download
one file and run:

```sh
curl -LO <release-asset-url>
chmod +x sqlite-ngt-cli-*
./sqlite-ngt-cli-* test.db "CREATE VIRTUAL TABLE t USING ngt(dim=3)"
```

The Linux binaries' only dynamic dependency is glibc >= 2.39 (Ubuntu
24.04+, Debian 13+, Fedora 40+); the x86_64 binary additionally requires
an AVX2-capable CPU (as above).  The CLI still loads other extensions
with `.load` normally.

## Build

Requirements: C++17 compiler (g++/clang), CMake >= 3.10, and OpenMP.  No
BLAS is needed — NGT is built with its QBG components disabled, so the
OpenBLAS dependency (and its NUMA/threading layer, which livelocks and
segfaults on some x86_64 VMs) is gone entirely.

```sh
make            # builds NGT (static), then ngt.so
make sqlite3    # builds a test sqlite3 shell (optional but convenient)
make cli        # builds the standalone sqlite-ngt CLI (see Install above)
make test       # runs the test suite
```

`make libngt` clones NGT into `ngt/` and builds `libngt.a` on first use.
LTO is disabled by default (`NGT_ENABLE_LTO=OFF`, applied from
`ngt-local.patch`) because g++ 15 on aarch64 fails with an ICE when
linking the extension with LTO.

The extension needs to be loaded with its entry point when the file name is
not `ngt.so`:

```sh
sqlite3 test.db ".load ./ngt"                # ngt.so -> sqlite3_ngt_init
sqlite3 test.db ".load ./ngt.so sqlite3_ngt_init"
```

### Build contract (one-liner)

`ngt.so` links the extension sources in `src/` with the static NGT library;
it contains no SQLite code (only `sqlite3ext.h` is needed).  Equivalent to
`make`:

```sh
g++ -O2 -fPIC -fopenmp \
    -I ngt/lib -I ngt/build/lib -I sqlite/sqlite-amalgamation-3540100 \
    src/*.cpp ngt/build/lib/NGT/libngt.a \
    -shared -lgomp -lpthread -lm -o ngt.so
```

Any SQLite >= 3.9 headers work in place of the amalgamation directory.

## Usage

```sql
CREATE VIRTUAL TABLE items USING ngt(
    dim = 3,                    -- required: vector dimensionality
    distance = 'l2',            -- optional: see table below (default l2)
    epsilon = 0.1,              -- optional: NGT search range (-1.0..1.0)
    rebuild = 1000,             -- optional: inserts before graph rebuild
    persist = 1,                -- optional: 0 disables the index cache
    graph = 'anng',             -- optional: 'snng' builds a seed-node graph,
                                -- 'osnng' builds SNNG then optimizes it (ONNG
                                -- pipeline over an SNNG edge pool)
    edges = 10,                 -- optional: neighbours connected per inserted
                                -- node (ANNG default 10, SNNG recipe 100)
    minedges = 10,              -- optional: per-node degree bounds (SNNG
    maxedges = 300,             -- prunes into them)
    multiplier = 0,             -- optional: insertion-search expansion
                                -- factor (<= 1.0 off; SNNG recipe 4.5)
    radius = 1.0,               -- optional: insertion exploration coefficient
                                -- (default 1.0 = insertion epsilon 0)
    optimize = 0,               -- optional: 1 runs NGT's GraphOptimizer on the
                                -- built graph (ANNG -> ONNG) after every build
    edgesearch = 0,             -- optional: max graph edges followed per node
                                -- in search (0 = unlimited; NGT's own CLI
                                -- default is 40)
    edgebase = 30, edgerate = 20  -- optional: dynamic edge size parameters,
                                -- used by queries passing edge_size = -2
);

-- FTS5-style: the first positional argument names the vector column
-- (default name is `vec`):
CREATE VIRTUAL TABLE docs USING ngt(embedding, dim = 8);

INSERT INTO items(rowid, vec) VALUES(1, '[1, 0, 0]');   -- explicit rowid
INSERT INTO items(vec) VALUES('[0, 1, 0]');             -- auto rowid

-- KNN search: k is taken from LIMIT, or the hidden k column, or defaults to 10
SELECT rowid, distance FROM items
 WHERE items MATCH '[1, 0, 0]' ORDER BY distance LIMIT 5;
SELECT rowid, distance FROM items
 WHERE items MATCH '[1, 0, 0]' AND k = 20;
SELECT rowid, distance FROM items
 WHERE items MATCH '[1, 0, 0]' ORDER BY distance LIMIT 10 OFFSET 5;

-- Table-valued-function form (vec1-compatible): the first argument is the
-- query vector, the second an optional '{K: 10, epsilon: 0.1}' options string
SELECT rowid, distance FROM items('[1, 0, 0]', '{K: 5}');
SELECT rowid FROM items('[1, 0, 0]') LIMIT 5;   -- LIMIT works too (K beats LIMIT)
```

| column     | meaning                                                        |
|------------|----------------------------------------------------------------|
| `vec`*     | the vector (text or float32 blob; reads back as a blob)        |
| `distance` | distance to the MATCH query vector (NULL outside MATCH)        |
| `k`        | *hidden* — number of results (overrides LIMIT, default 10)     |
| `params`   | *hidden* — TVF second argument, `'{K: 10, epsilon: 0.1}'`      |
| `<table>`  | *hidden* — same name as the table; the MATCH query vector, or the first TVF argument |

\* The vector column defaults to `vec`; choose another name with the first
module argument (`USING ngt(embedding, dim = 8)`).  The name must be a plain
identifier and must not collide with `distance`, `k`, `rowid` or the table
name.

Distances (`q` = query, `v` = vector):

| name                | formula                                   |
|---------------------|-------------------------------------------|
| `l2`                | Euclidean distance                        |
| `l1`                | sum of absolute differences               |
| `angle`             | arccos of cosine similarity               |
| `cosine`            | `1 - cos(q, v)` (unsigned)                |
| `normalized-angle`  | like `angle`, vectors pre-normalized      |
| `normalized-cosine` | like `cosine`, vectors pre-normalized     |
| `normalized-l2`     | `sqrt(2 - 2*cos)`                         |

Notes:

- `MATCH` without `LIMIT`/`k` still returns up to 10 rows (default k), so
  use `k = 0` or a subquery if you only want to test existence.
- Result count precedence (highest first): the hidden `k` column, then
  `K` in the TVF params string, then `LIMIT`, then the default (10).
  `epsilon` in the params string overrides the module-level epsilon for
  that one query.
- `edge_size` in the TVF params string caps the graph edges followed
  per node for that query: `0` = unlimited (default), `-1` = the module
  `edgesearch` value, a positive integer = the cap, `-2` = NGT's
  dynamic edge size (`edgebase + 10^(epsilon * edgerate)`).  Lower
  caps trade recall for throughput (measured: edge_size 32 at
  epsilon 0.3 keeps ~98% recall at ~1.5x the default throughput —
  see docs/bench.md).
- `DELETE` and `UPDATE` take effect immediately.  A row that is already
  part of the graph is removed from it with NGT's `remove()`; a row that
  is still in the insert buffer is dropped or replaced in the buffer.
  Neither requires a reload of the index.
- Rows inserted since the last graph build (the "delta" buffer) are found
  immediately: their exact distances are computed in software and merged
  into the result.  The buffer is flushed into the NGT object repository
  when the graph is (re)built.
- The in-memory index is reloaded from the shadow table after a rollback
  or a failed write; the graph itself is built lazily on the first
  `MATCH` after such a reload.
- Changes committed by *other connections* to the same database are
  detected through `PRAGMA data_version` and picked up on the next query
  (own commits do not trigger a reload).
- `graph = 'snng'` selects NGT's seed-node graph (edge pruning at insert
  time, NGT CLI recipe: 100 edges x 4.5x insertion search) instead of the
  default ANNG.  Expect a much slower build (measured ~40x on glove-100
  x 200k) and a ~2.2x larger index (SNNG keeps incoming edges).  Search
  is slower than ANNG at practical recall (~99%) but faster in the
  near-exact regime (100% @ ~240 QPS vs ANNG's ~77) — see docs/bench.md.
  ANNG remains the recommended default.  The recipe values can be
  overridden per table with the `edges` / `multiplier` / `minedges` /
  `maxedges` module args (measured: `edges = 30` builds SNNG ~3.3x
  faster and 1.5x smaller than the recipe, with the same 100% recall at
  epsilon 0.3 — see docs/bench.md).
- `graph = 'osnng'` builds an SNNG and then runs the same optimizer pass as
  `optimize = 1`, yielding an ONNG built from the SNNG's pruned edge pool
  (the optimizer re-picks ~10 outgoing / ~120 incoming edges from whatever
  graph it is given, so edge pool quality is what carries over).  It implies
  `optimize = 1` (combining it with `optimize = 0` is rejected) and inherits
  the SNNG build cost — pair it with `edges = 30` to keep that in check.
  The build-side SNNG args (`edges` / `multiplier` / `minedges` /
  `maxedges`) all apply.  Measured on glove-100 x 200k, OSNNG is the new
  best in the high-recall bands: `edges = 30` gives 90.6% @ ~8,100 QPS
  (epsilon 0.1), 99.6% @ ~1,530 (epsilon 0.2) and 100% @ ~430 (epsilon 0.3,
  1.3x the plain SNNG30) at a cost of 183s build / 256MB; the recipe base
  (100 edges) reaches 94.8% @ ~5,500.  The low-recall speed crown stays
  with ONNG (see docs/bench.md).
- `optimize = 1` runs NGT's GraphOptimizer on the built graph after every
  build (the standard ANNG -> ONNG path: save, batch-optimize, swap the
  optimized index in).  Object ids survive, so the rowid map keeps
  working; on any failure the ANNG is kept (best effort, like the index
  cache).  The optimizer costs a fixed ~20-25s per build regardless of
  table size (a sampling loop that barely depends on the data), so it
  suits read-heavy tables — or pair it with a high `rebuild` threshold.
  Measured on glove-100 x 200k: build 34.2s (~10s ANNG + ~24s optimize),
  DB 204.5MB (smaller than ANNG's 212MB), and the best zero-parameter
  search profile: epsilon 0.3 -> 98.8% @ ~1,030 QPS (~1.4x the default
  ANNG), epsilon 0.1 -> 69% @ ~19,000 QPS (the fastest low-recall point
  of any configuration, vec1 included) — see docs/bench.md.
  Small tables: NGT's optimizer tune-up can degenerate there (a dynamic
  edge-size pair that collapses to one edge per node, returning wrong
  K:1 answers).  The extension detects that signature after optimizing
  and after restoring an index cache, and restores sane coefficients —
  small optimize=1/osnng tables answer exactly like optimize=0 (existing
  caches are repaired on load).

### Scalar functions

Index-free vector helpers, registered on `.load`.  They accept the same
input formats as the virtual table (JSON-array text, float32 blobs, bare
numbers for 1-d vectors); a NULL argument yields NULL.

| function | description |
|----------|-------------|
| `ngt_distance(v1, v2[, metric])` | exact distance outside any index; `metric` defaults to `'l2'` and uses the same names as the module's `distance=` option |
| `ngt_normalize(v)` | the L2-normalized vector, returned in the input's format (blob → blob, text → text, number → number) |
| `ngt_to_blob(v)` | the vector as a float32 blob (native endianness) |
| `ngt_to_text(v)` | the vector as JSON-array text, e.g. `[0.1,0.2]` |
| `ngt_dim(v)` | the number of vector components |

```sql
SELECT ngt_distance('[3,4]', '[0,0]');              -- 5.0
SELECT ngt_distance('[1,0]', '[0,1]', 'cosine');    -- 1.0
SELECT ngt_normalize('[3,4]');                      -- [0.6,0.8]
SELECT ngt_to_text(ngt_to_blob('[0.1,0.2]'));       -- [0.1,0.2] (exact round trip)
```

Notes: text output uses the shortest decimal form that reads back as the
same float32 value.  `ngt_normalize` and the angular/cosine metrics of
`ngt_distance` raise an error for zero vectors (the distance is undefined
there); `l1`/`l2` accept them.  Dimension mismatches and malformed inputs
are errors, mirroring the virtual table's strictness.

## Index persistence

After each graph build the serialized index is stored in a second shadow
table, `<name>_index`, as a single row `(id, hash, data)`; `data` holds the
NGT index files (`obj`, `grp`, `tre`, `prf`) plus a rowid↔object-id map in
a self-contained container.  A connection that reopens the database loads
the graph from there instead of rebuilding it.

The cache is a pure optimization and is validated on every use:

- At save time the in-memory mirror (graph rows + delta buffer) must hash
  to exactly the shadow table's content hash, otherwise the save is
  skipped — a stale mirror (direct shadow edits, another connection's
  commits) can never poison the cache.
- At load time the stored hash must match a fresh hash of the shadow
  table, otherwise the cache is ignored and the normal lazy rebuild runs.

Every save failure (read-only database, missing table, disk full, ...) is
swallowed: the in-memory index works either way.  Tables created by older
versions have no `_index` table and quietly run without persistence.  Pass
`persist = 0` to disable the cache for a table.  Note the `data` blob is
an opaque cache: it is safe to `DELETE FROM t_index` at any time (the next
connection rebuilds), and `.dump`/backup files carry it along unless
deleted first.

## Testing

```sh
make test
```

The suite copies `ngt.so` and `sqlite3` to a fresh temp file on a local
filesystem before loading (see the warning below), runs 62 cases covering
KNN ordering, blob/text vectors, LIMIT/OFFSET/k, persistence, savepoints,
immediate DELETE/UPDATE, rename/drop, all metrics, error handling and a
2000-row recall check.

## Known pitfalls

### Loading from a shared/network filesystem (9p / NFS / CIFS)

**Never load the freshly-rebuilt `ngt.so` directly from a directory on a
shared filesystem.**  Symptom: random `SIGSEGV`/`SIGILL` inside the
extension right after `.load`, in ~2-30% of runs, with crash PCs scattered
over unrelated functions (or in the middle of relocation tables) — a
mixture of old and new code pages being executed.

Cause: `dlopen()` mmaps the file; on shared filesystems the kernel may
serve stale cached pages for a file that was overwritten in place (i.e.
by every rebuild).  Verified on a QEMU/KVM 9p share (`virtio, access=client`):
byte-identical copies of the same binary crash ~15-30% of the time when
loaded from the share and 0/200 times when loaded from tmpfs.

Workarounds (the test suite uses the first one):

```sh
cp ngt.so /tmp/ngt.so && sqlite3 test.db ".load /tmp/ngt.so"   # fresh file
# or make sure each build writes a new file:
rm -f ngt.so && make ngt.so
```

Absolute vs relative `.load` paths are irrelevant — what matters is whether
the *file* has an overwrite history on the shared filesystem.

## Files

```
src/              extension sources, internal headers, and module defaults
Makefile          build + test entry points
ngt-local.patch   local NGT modifications (auto-applied after `make libngt` clones ngt/)
ngt/              vendored NGT (git clone; build dir created by make) — not tracked
sqlite/           SQLite amalgamation + headers (downloaded by make sqlite3) — not tracked
test/run.sh       test suite
bench/            benchmark vs vec1 on glove-100-angular (see docs/bench.md)
```

## License

MIT (see [LICENSE](LICENSE)).  NGT, which `make libngt` clones and builds
from its upstream repository at build time, is distributed under the
Apache License 2.0 by its upstream project; binaries you build contain
NGT code and remain subject to its license.  SQLite itself is in the
public domain.
