#!/bin/bash
# ANN benchmark: sqlite-ngt (NGT proximity graph, exact distances)
# vs vec1 (SQLite ext/vec1, IVF) vs plain SQL brute force, on the
# ann-benchmarks glove-100-angular dataset (public domain).
#
# Usage:  bench/run.sh
# Env:    VEC1_SO    path to a built vec1.so     (default /tmp/opencode/vec1.so)
#         GLOVE_H5   path to glove-100-angular.hdf5
#         BENCH_ROOT working directory            (default /tmp/opencode/bench,
#                                               must be a local/tmpfs filesystem:
#                                               DB I/O and dlopen() on 9p shares
#                                               are unreliable/slow)
#
# Everything runs in one place: dataset preparation (bench/prepare_glove.py)
# builds a shared base.db (base vectors + queries + numpy ground truth), then
# each engine gets its own database, is timed through insert/build/reopen
# phases and a recall/QPS sweep, and a markdown summary is printed at the end.
set -euo pipefail
cd "$(dirname "$0")/.."

NBASE=200000
NQ=300
K=10
NBUCKET=448                       # ~sqrt(NBASE) IVF buckets for vec1
NGT_EPS=("0.1" "0.3" "0.6" "1.0")
VEC1_NPROBE=("0.02" "0.05" "0.1" "0.25" "0.5" "448")

ROOT=${BENCH_ROOT:-/tmp/opencode/bench}
NGT_TAG=${NGT_TAG:-}                       # label/workdir suffix, e.g. snng
NGT_GRAPH=${NGT_GRAPH:-anng}               # graph= module arg for the ngt table
NGT_ONLY=${NGT_ONLY:-0}                    # 1: skip the vec1 and brute-force phases
NGT_EXTRA=${NGT_EXTRA:-}                   # extra module args, e.g. "edges = 20"
WORK=$ROOT/work${NGT_TAG:+-$NGT_TAG}
VEC1_SO=${VEC1_SO:-/tmp/opencode/vec1.so}
GLOVE=${GLOVE_H5:-/tmp/opencode/glove-100-angular.hdf5}

mkdir -p "$ROOT"
rm -rf "$WORK"
mkdir -p "$WORK"

# Loading .so files from a 9p share is unsafe (stale mmap pages), and DB I/O
# on the share would dominate the numbers: run everything from tmpfs.
cp ./ngt.so "$WORK/ngt.so"
cp ./sqlite3 "$WORK/sqlite3"
cp "$VEC1_SO" "$WORK/vec1.so"
SQLITE="$WORK/sqlite3"

# ---------------------------------------------------------------- dataset
if [ ! -f "$ROOT/base.db" ]; then
  echo "== preparing dataset =="
  python3 bench/prepare_glove.py "$GLOVE" "$ROOT/base.db" "$NBASE" "$NQ" "$K"
fi

# timed LABEL CMD...  -- appends "LABEL<TAB>seconds" to $WORK/timings.tsv
TIMINGS="$WORK/timings.tsv"; : > "$TIMINGS"
timed() {
  local label="$1"; shift
  local t0 t1
  t0=$(date +%s.%N)
  "$@" > "$WORK/$label.out" 2> "$WORK/$label.err" || {
    echo "FAILED: $label"; tail -5 "$WORK/$label.err"; exit 1; }
  t1=$(date +%s.%N)
  awk -v l="$label" -v a="$t0" -v b="$t1" 'BEGIN{printf "%s\t%.3f\n", l, b-a}' \
    | tee -a "$TIMINGS"
}

# ---------------------------------------------------------------- sqlite-ngt
echo "== sqlite-ngt ($NGT_GRAPH) =="
NGTDB="$WORK/ngt.db"; rm -f "$NGTDB"
GRAPHARG=""
[ "$NGT_GRAPH" != "anng" ] && GRAPHARG=", graph = '$NGT_GRAPH'"
[ -n "$NGT_EXTRA" ] && GRAPHARG="$GRAPHARG, $NGT_EXTRA"
timed ngt-insert  $SQLITE "$NGTDB" <<SQL
.bail on
.load $WORK/ngt.so
ATTACH '$ROOT/base.db' AS base;
CREATE VIRTUAL TABLE items USING ngt(v, dim=100, distance='cosine'$GRAPHARG);
INSERT INTO items(rowid, v) SELECT id, v FROM base.base;
SQL
# First MATCH: reload + graph build + persist to <name>_index
timed ngt-build   $SQLITE "$NGTDB" <<SQL
.bail on
.load $WORK/ngt.so
ATTACH '$ROOT/base.db' AS base;
SELECT count(*) FROM (SELECT rowid FROM items
 WHERE items MATCH (SELECT v FROM base.q WHERE i = 1) AND k = 1);
SQL
# Sweep: for each epsilon one timed batch (INSERT INTO res) + recall via gt join
{
  echo ".bail on"
  echo ".load $WORK/ngt.so"
  echo "ATTACH '$ROOT/base.db' AS base;"
  echo "CREATE TEMP TABLE res(qi INTEGER, id INTEGER);"
  # Warm-up: the first search loads the persisted index cache (~0.2s for
  # ~115 MB), which would otherwise be charged to the first timed batch.
  echo "INSERT INTO res SELECT q.i, r.rowid FROM base.q"
  echo " CROSS JOIN items(q.v, '{K: $K}') r;"
  for eps in "${NGT_EPS[@]}"; do
    echo "DELETE FROM res;"
    echo ".timer on"
    echo "INSERT INTO res SELECT q.i, r.rowid FROM base.q"
    echo " CROSS JOIN items(q.v, '{K: $K, epsilon: $eps}') r;"
    echo ".timer off"
    echo "SELECT 'ngt|$eps|' || round(100.0*count(*)/$((NQ*K)),2)"
    echo " FROM res JOIN base.gt g ON g.qi=res.qi AND g.id=res.id;"
  done
  echo "SELECT 'ngtcache|' || round(length(data)/1048576.0,1) FROM items_index;"
} > "$WORK/ngt-sweep.sql"
$SQLITE "$NGTDB" < "$WORK/ngt-sweep.sql" > "$WORK/ngt-sweep.out" 2>&1
timed ngt-reopen  $SQLITE "$NGTDB" <<SQL
.bail on
.load $WORK/ngt.so
ATTACH '$ROOT/base.db' AS base;
SELECT count(*) FROM (SELECT rowid FROM items
 WHERE items MATCH (SELECT v FROM base.q WHERE i = 1) AND k = 1);
SQL

# ---------------------------------------------------------------- vec1
if [ "$NGT_ONLY" != "1" ]; then
echo "== vec1 =="
V1DB="$WORK/vec1.db"; rm -f "$V1DB"
timed v1-insert   $SQLITE "$V1DB" <<SQL
.bail on
.load $WORK/vec1.so
ATTACH '$ROOT/base.db' AS base;
CREATE VIRTUAL TABLE vv USING vec1(v);
INSERT INTO vv(rowid, v) SELECT id, v FROM base.base;
SQL
timed v1-train    $SQLITE "$V1DB" <<SQL
.bail on
.load $WORK/vec1.so
CREATE TEMP TABLE model(m BLOB);
INSERT INTO model SELECT vec1_train(v, '{"distance": "cos", "nbucket": $NBUCKET}') FROM vv;
SQL
timed v1-rebuild  $SQLITE "$V1DB" <<SQL
.bail on
.load $WORK/vec1.so
CREATE TEMP TABLE model(m BLOB);
INSERT INTO model SELECT vec1_train(v, '{"distance": "cos", "nbucket": $NBUCKET}') FROM vv;
INSERT INTO vv(cmd, arg) SELECT 'rebuild', m FROM model;
SQL
{
  echo ".bail on"
  echo ".load $WORK/vec1.so"
  echo "ATTACH '$ROOT/base.db' AS base;"
  echo "CREATE TEMP TABLE res(qi INTEGER, id INTEGER);"
  # Warm-up: keep the first timed batch free of one-time load costs.
  echo "INSERT INTO res SELECT q.i, r.rowid FROM base.q"
  echo " CROSS JOIN vv(q.v, '{\"K\": $K, \"nprobe\": ${VEC1_NPROBE[0]}}') r;"
  for np in "${VEC1_NPROBE[@]}"; do
    echo "DELETE FROM res;"
    echo ".timer on"
    echo "INSERT INTO res SELECT q.i, r.rowid FROM base.q"
    echo " CROSS JOIN vv(q.v, '{\"K\": $K, \"nprobe\": $np}') r;"
    echo ".timer off"
    echo "SELECT 'vec1|$np|' || round(100.0*count(*)/$((NQ*K)),2)"
    echo " FROM res JOIN base.gt g ON g.qi=res.qi AND g.id=res.id;"
  done
} > "$WORK/v1-sweep.sql"
$SQLITE "$V1DB" < "$WORK/v1-sweep.sql" > "$WORK/v1-sweep.out" 2>&1
timed v1-reopen   $SQLITE "$V1DB" <<SQL
.bail on
.load $WORK/vec1.so
ATTACH '$ROOT/base.db' AS base;
SELECT count(*) FROM (SELECT rowid FROM
 vv((SELECT v FROM base.q WHERE i = 1), '{"K": $K}') r);
SQL

# ---------------------------------------------------------------- brute force
fi   # NGT_ONLY
if [ "$NGT_ONLY" != "1" ]; then
echo "== brute force (no index) =="
{
  echo ".bail on"
  echo ".load $WORK/vec1.so"
  echo ".timer on"
  for i in $(seq 1 "$NQ"); do
    echo "SELECT group_concat(id) FROM (SELECT id FROM base"
    echo " ORDER BY vec1_cos_distance(v, (SELECT v FROM q WHERE i = $i)) LIMIT $K);"
  done
} > "$WORK/bf.sql"
timed bf $SQLITE "$ROOT/base.db" < "$WORK/bf.sql"
fi   # NGT_ONLY

# ---------------------------------------------------------------- summary
echo
NGTLABEL="sqlite-ngt"
[ "$NGT_GRAPH" != "anng" ] && NGTLABEL="sqlite-ngt($NGT_GRAPH)"
python3 - "$WORK" "$ROOT" "$NQ" "$K" "$NGTLABEL" <<'PYEOF'
import re, sys, os
work, root, nq, k = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
ngtlabel = sys.argv[5]
tim = {}
for line in open(os.path.join(work, "timings.tsv")):
    a, b = line.rsplit("\t", 1)
    tim[a.strip()] = float(b)

def parse_sweep(path, engine):
    try:
        txt = open(os.path.join(work, path)).read()
    except FileNotFoundError:
        return []
    times = [float(x) for x in re.findall(r"Run Time: real ([0-9.]+)", txt)]
    rows = re.findall(rf"^{engine}\|([0-9.]+)\|([0-9.]+)$", txt, re.M)
    return list(zip(times, rows))

ngt = parse_sweep("ngt-sweep.out", "ngt")
v1 = parse_sweep("v1-sweep.out", "vec1")

def mb(p):
    return os.path.getsize(p) / 1e6 if os.path.exists(p) else 0

print("### Build & storage\n")
cache = re.search(r"^ngtcache\|([0-9.]+)$", open(os.path.join(work, "ngt-sweep.out")).read(), re.M)
cache_s = f" (index cache {cache.group(1)} MB)" if cache else ""
print("| engine | insert s | index build s | reopen s | DB MB |")
print("|---|---|---|---|---|")
print(f"| {ngtlabel} | {tim['ngt-insert']:.2f} | {tim['ngt-build']:.2f} "
      f"| {tim['ngt-reopen']:.3f} | {mb(os.path.join(work,'ngt.db')):.1f}{cache_s} |")
if 'v1-insert' in tim:
    v1build = tim['v1-train'] + tim['v1-rebuild']
    print(f"| vec1 | {tim['v1-insert']:.2f} | {v1build:.2f} "
          f"(train {tim['v1-train']:.2f} + rebuild {tim['v1-rebuild']:.2f}) "
          f"| {tim['v1-reopen']:.3f} | {mb(os.path.join(work,'vec1.db')):.1f} |")
    print(f"| brute force | - | - | - | {mb(os.path.join(root,'base.db')):.1f} |")

print("\n### Search: recall@%d / QPS (%d queries)\n" % (k, nq))
print("| engine | param | recall@%d %% | QPS |" % k)
print("|---|---|---|---|")
for t, (param, rec) in ngt:
    print(f"| {ngtlabel} | epsilon {param} | {rec} | {nq/t:.1f} |")
for t, (param, rec) in v1:
    print(f"| vec1 | nprobe {param} | {rec} | {nq/t:.1f} |")
if 'bf' in tim:
    print(f"| brute force | full scan | 100 | {nq/tim['bf']:.1f} |")
PYEOF
echo
echo "raw outputs: $WORK"
