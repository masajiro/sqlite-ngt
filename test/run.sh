#!/bin/bash
# Test suite for the sqlite-ngt extension.
#
# Usage: ./test/run.sh          (uses ./ngt.so and ./sqlite3)
#
# Each test feeds SQL to a fresh database through the sqlite3 shell and
# compares the textual output with the expected output.  Distances are
# compared with round(distance, 6) to stay independent of formatting.
#
# NGT is built with -ffast-math -march=native, so vector normalization can
# pick up a 1-2 ULP float error that varies with the build CPU's codegen
# (rsqrt+NR vs sqrt+div).  For self-distance queries cosine reads that
# error directly (~2-5e-7) and normalized-l2 amplifies it to ~5e-4..1e-3
# through the sqrt(2*(1-cos)) conversion, so those assertions snap
# sub-0.005 values to 0 instead of demanding an exact 0.0.

set -u
cd "$(dirname "$0")/.."

# The extension must NOT be loaded directly out of this directory when the
# directory lives on a shared/network filesystem (9p, NFS, CIFS, ...).
# After a rebuild, dlopen()'s mmap of the overwritten file can serve stale
# code pages and the process dies with random SIGSEGV/SIGILL inside the
# extension.  Copying the binaries to a fresh file on a local filesystem
# (tmpfs) makes every run deterministic.
NGT_TMPDIR="${TMPDIR:-/tmp}/sqlite_ngt_test_$$"
mkdir -p "$NGT_TMPDIR"
cp ./ngt.so "$NGT_TMPDIR/ngt.so"
cp ./sqlite3 "$NGT_TMPDIR/sqlite3"
NGT_SO="$NGT_TMPDIR/ngt.so"
SQLITE="$NGT_TMPDIR/sqlite3"
DB="$NGT_TMPDIR/test.db"
TMP_SQL="$NGT_TMPDIR/test.sql"

# GNU coreutils helpers are optional (absent on macOS): fall back to a
# plain invocation without per-test timeout/unbuffered output there.
TIMEOUT_BIN=$(command -v timeout 2>/dev/null || true)
STDBUF_BIN=$(command -v stdbuf 2>/dev/null || true)
# Per-invocation timeout in seconds.  The default fits CI runners; slow
# environments (e.g. emulated VMs) can raise it via the environment.
NGT_TEST_TIMEOUT=${NGT_TEST_TIMEOUT:-300}

PASS=0
FAIL=0
FAILED_NAMES=()
echo "env: nproc=$(nproc 2>/dev/null || echo '?') OMP_NUM_THREADS=${OMP_NUM_THREADS:-<unset>}"

cleanup() {
  rm -rf "$NGT_TMPDIR"
}
trap cleanup EXIT

# run_test NAME DBFILE SQL
#   Executes SQL on DBFILE and prints the output.
#   The shell's stdout is unbuffered (stdbuf) so output written before an
#   abnormal death is not lost, and a hard per-invocation timeout turns a
#   hang into a visible "[exit 124]" marker instead of a silent stall.
run_sql() {
  local dbfile="$1" sql="$2" rc t0 t1
  printf '.load %s\n%s\n' "$NGT_SO" "$sql" > "$TMP_SQL"
  t0=$(date +%s)
  if [ -n "$STDBUF_BIN" ] && [ -n "$TIMEOUT_BIN" ]; then
    "$STDBUF_BIN" -o0 -e0 "$TIMEOUT_BIN" "$NGT_TEST_TIMEOUT" "$SQLITE" "$dbfile" ".read $TMP_SQL" 2>&1
  else
    "$SQLITE" "$dbfile" ".read $TMP_SQL" 2>&1
  fi
  rc=$?
  t1=$(date +%s)
  # timing/exit to stderr so it lands in the CI log without polluting the
  # captured comparison output
  printf '[run_sql took %ss, exit %d]\n' "$((t1 - t0))" "$rc" >&2
  if [ "$rc" -ne 0 ]; then
    printf '[sqlite3 exit %d]\n' "$rc"
  fi
}

# check NAME EXPECTED ACTUAL
check() {
  local name="$1" expected="$2" actual="$3"
  if [ "$expected" == "$actual" ]; then
    PASS=$((PASS + 1))
    printf 'ok   %s\n' "$name"
  else
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("$name")
    printf 'FAIL %s\n  expected:\n' "$name"
    printf '%s\n' "$expected" | sed 's/^/    | /'
    printf '  actual:\n'
    printf '%s\n' "$actual" | sed 's/^/    | /'
    if [ "${NGT_TEST_FAILFAST:-0}" = "1" ]; then
      echo "FAILFAST: stopping at the first failure"
      exit 1
    fi
  fi
}

# check_match NAME PATTERN ACTUAL  (single-line pattern via grep -E)
check_match() {
  local name="$1" pattern="$2" actual="$3"
  if printf '%s' "$actual" | grep -qE "$pattern"; then
    PASS=$((PASS + 1))
    printf 'ok   %s\n' "$name"
  else
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("$name")
    printf 'FAIL %s\n  pattern: %s\n  actual:\n' "$name" "$pattern"
    printf '%s\n' "$actual" | sed 's/^/    | /'
    if [ "${NGT_TEST_FAILFAST:-0}" = "1" ]; then
      echo "FAILFAST: stopping at the first failure"
      exit 1
    fi
  fi
}

# -----------------------------------------------------------------------
echo "== basic KNN (l2, text vectors) =="

DB1=$DB; rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE items USING ngt(dim=3, distance='l2');
INSERT INTO items(rowid, vec) VALUES(1, '[0, 0, 0]');
INSERT INTO items(rowid, vec) VALUES(2, '[1, 0, 0]');
INSERT INTO items(rowid, vec) VALUES(3, '[0, 1, 0]');
INSERT INTO items(rowid, vec) VALUES(4, '[0, 0, 1]');
INSERT INTO items(rowid, vec) VALUES(5, '[1, 1, 1]');
SELECT rowid, round(distance, 6) FROM items WHERE items MATCH '[1, 0, 0]' ORDER BY distance LIMIT 3;
")
check "knn order and distances" "2|0.0
1|1.0
3|1.414214" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT rowid, round(distance, 6) FROM items WHERE vec MATCH '[0, 1, 0]' ORDER BY distance LIMIT 2;
")
check "vec MATCH form also works" "3|0.0
1|1.0" "$OUT"

# -----------------------------------------------------------------------
echo "== blob vectors =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE b USING ngt(dim=2);
INSERT INTO b(rowid, vec) VALUES(1, x'0000803f00000000');  -- [1.0, 0.0]
INSERT INTO b(rowid, vec) VALUES(2, x'000000000000803f');  -- [0.0, 1.0]
SELECT rowid, round(distance, 6) FROM b WHERE b MATCH x'0000803f00000000' ORDER BY distance LIMIT 2;
")
check "blob insert and blob query" "1|0.0
2|1.414214" "$OUT"

# -----------------------------------------------------------------------
echo "== implicit rowid, nextId tracking =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE t USING ngt(dim=1);
INSERT INTO t(rowid, vec) VALUES(10, '[1]');
INSERT INTO t(vec) VALUES('[2]');
INSERT INTO t(vec) VALUES('[3]');
SELECT rowid FROM t ORDER BY rowid;
DELETE FROM t WHERE rowid = 11;
INSERT INTO t(vec) VALUES('[4]');
SELECT rowid FROM t ORDER BY rowid;
")
check "implicit rowids after delete" "10
11
12
10
12
13" "$OUT"

# -----------------------------------------------------------------------
echo "== DELETE + UPDATE reflect in search =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=3, distance='l2');
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0, 0]');
INSERT INTO v(rowid, vec) VALUES(2, '[0, 1, 0]');
DELETE FROM v WHERE rowid = 2;
SELECT count(*) FROM v WHERE v MATCH '[0, 1, 0]' AND k = 5;
UPDATE v SET vec = '[0, 2, 0]' WHERE rowid = 1;
SELECT rowid, round(distance, 6) FROM v WHERE v MATCH '[0, 1, 0]' AND k = 1;
")
check "delete/update reflect in knn" "1
1|1.0" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT rowid FROM v WHERE v MATCH '[0, 1, 0]' ORDER BY distance LIMIT 1;
")
check "repeated search consistent" "1" "$OUT"

# -----------------------------------------------------------------------
echo "== immediate DELETE/UPDATE on built graph and delta buffer =="

# Mass delete after the graph is built: removed rows' repository slots are
# detached in place; later searches and rebuilds must be unaffected.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2, distance='l2');
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x < 60)
INSERT INTO v(rowid, vec) SELECT x, '[' || (x % 10) || ', 0]' FROM c;
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 60;
DELETE FROM v WHERE rowid % 2 = 0;
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 60;
INSERT INTO v(rowid, vec) VALUES(100, '[0.5, 0]');
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 60;
")
check "mass delete after build; insert after delete" "60
30
31" "$OUT"

# Deleting every row must leave a working, empty table.
OUT=$(run_sql "$DB1" "
DELETE FROM v;
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 60;
SELECT count(*) FROM v;
")
check "delete all rows; empty table searchable" "0
0" "$OUT"

# Rows deleted before the first build never reach the repository.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2, distance='l2');
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0]'), (2, '[2, 0]'), (3, '[3, 0]'), (4, '[4, 0]');
DELETE FROM v WHERE rowid = 2;
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 10;
")
check "delete buffered rows before first build" "3" "$OUT"

# UPDATE of a graph row drops the old vector from the graph right away.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2, distance='l2');
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0]'), (2, '[2, 0]');
SELECT count(*) FROM v WHERE v MATCH '[1, 0]' AND k = 5;
UPDATE v SET vec = '[9, 9]' WHERE rowid = 1;
SELECT rowid FROM v WHERE v MATCH '[1, 0]' ORDER BY distance LIMIT 1;
SELECT rowid FROM v WHERE v MATCH '[9, 9]' ORDER BY distance LIMIT 1;
")
check "update graph row reflects immediately" "2
2
1" "$OUT"

# UPDATE of a buffered row and a rowid change are immediate, too.
OUT=$(run_sql "$DB1" "
INSERT INTO v(rowid, vec) VALUES(3, '[0, 0]');
UPDATE v SET vec = '[0, 3]' WHERE rowid = 3;
SELECT rowid FROM v WHERE v MATCH '[0, 3]' ORDER BY distance LIMIT 1;
UPDATE v SET rowid = 7 WHERE rowid = 2;
SELECT rowid, round(distance, 6) FROM v WHERE v MATCH '[2, 0]' ORDER BY distance LIMIT 1;
")
check "update buffered row and rowid change" "3
7|0.0" "$OUT"

# A deleted rowid can be reused immediately.
OUT=$(run_sql "$DB1" "
DELETE FROM v WHERE rowid = 7;
INSERT INTO v(rowid, vec) VALUES(7, '[7, 7]');
SELECT rowid FROM v WHERE v MATCH '[7, 7]' ORDER BY distance LIMIT 1;
")
check "rowid reusable after delete" "7" "$OUT"

# Rebuild cycles: deletes leave detached repository slots that are only
# partially recycled by later inserts before the incremental build.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE r USING ngt(dim=2, distance='l2', rebuild=3);
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x < 8)
INSERT INTO r(rowid, vec) SELECT x, '[' || x || ', 0]' FROM c;
SELECT count(*) FROM r WHERE r MATCH '[1, 0]' AND k = 10;
DELETE FROM r WHERE rowid <= 5;
INSERT INTO r(rowid, vec) VALUES(11, '[0.5, 0]'), (12, '[0.6, 0]'), (13, '[0.7, 0]');
SELECT count(*) FROM r WHERE r MATCH '[1, 0]' AND k = 10;
DELETE FROM r WHERE rowid >= 11;
SELECT count(*) FROM r WHERE r MATCH '[1, 0]' AND k = 10;
")
check "rebuild cycles with detached slots" "8
6
3" "$OUT"

# -----------------------------------------------------------------------
echo "== LIMIT / OFFSET / k =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2);
INSERT INTO v(rowid, vec) VALUES(1, '[0, 0]');
INSERT INTO v(rowid, vec) VALUES(2, '[1, 0]');
INSERT INTO v(rowid, vec) VALUES(3, '[2, 0]');
INSERT INTO v(rowid, vec) VALUES(4, '[3, 0]');
SELECT rowid FROM v WHERE v MATCH '[0, 0]' ORDER BY distance LIMIT 2 OFFSET 1;
SELECT '---';
SELECT rowid FROM v WHERE v MATCH '[0, 0]' ORDER BY distance LIMIT -1;
SELECT '---';
SELECT count(*) FROM (SELECT rowid FROM v WHERE v MATCH '[0, 0]' AND k = 3);
SELECT '---';
SELECT count(*) FROM (SELECT rowid FROM v WHERE v MATCH '[0, 0]' AND k = 0);
SELECT '---';
SELECT count(*) FROM (SELECT rowid FROM v WHERE v MATCH '[0, 0]' AND k = NULL);
")
check "limit/offset window" "2
3
---
1
2
3
4
---
3
---
0
---
0" "$OUT"

# -----------------------------------------------------------------------
echo "== persistence across connections =="

rm -f "$DB1"
run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2, distance='cosine');
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0]');
INSERT INTO v(rowid, vec) VALUES(2, '[1, 1]');
" > /dev/null
OUT=$(run_sql "$DB1" "
SELECT rowid, CASE WHEN distance < 0.005 THEN 0.0 ELSE round(distance, 6) END
  FROM v WHERE v MATCH '[1, 0]' ORDER BY distance LIMIT 2;
")
check "data visible after reopen" "1|0.0
2|0.292893" "$OUT"

# -----------------------------------------------------------------------
echo "== savepoints and transactions =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2);
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0]');
SAVEPOINT sp;
INSERT INTO v(vec) VALUES('[9, 9]');
SELECT count(*) FROM v;
ROLLBACK TO sp;
RELEASE sp;
SELECT count(*) FROM v;
SELECT count(*) FROM (SELECT rowid FROM v WHERE v MATCH '[9, 9]');
BEGIN;
INSERT INTO v(vec) VALUES('[8, 8]');
ROLLBACK;
SELECT count(*) FROM v;
SAVEPOINT sp2;
INSERT INTO v(vec) VALUES('[7, 7]');
RELEASE sp2;
SELECT rowid, round(distance, 6) FROM v WHERE v MATCH '[7, 7]' ORDER BY distance LIMIT 1;
")
check "savepoint rollback / commit" "2
1
1
1
2|0.0" "$OUT"

# -----------------------------------------------------------------------
echo "== ALTER TABLE RENAME / DROP =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2);
INSERT INTO v(rowid, vec) VALUES(1, '[1, 0]');
ALTER TABLE v RENAME TO vecs;
SELECT rowid, round(distance, 6) FROM vecs WHERE vecs MATCH '[1, 0]' ORDER BY distance LIMIT 1;
DROP TABLE vecs;
SELECT count(*) FROM sqlite_master WHERE type='table';
")
check "rename keeps working; drop removes shadow" "1|0.0
0" "$OUT"

# -----------------------------------------------------------------------
echo "== distance metrics =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE va USING ngt(dim=2, distance='angle');
INSERT INTO va(rowid, vec) VALUES(1, '[1, 0]');
INSERT INTO va(rowid, vec) VALUES(2, '[1, 1]');
INSERT INTO va(rowid, vec) VALUES(3, '[0, 1]');
SELECT rowid, round(distance, 6) FROM va WHERE va MATCH '[1, 0]' ORDER BY distance LIMIT 3;
")
check "angle: 0, pi/4, pi/2" "1|0.0
2|0.785398
3|1.570796" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE vc USING ngt(dim=2, distance='cosine');
INSERT INTO vc(rowid, vec) VALUES(1, '[1, 0]');
INSERT INTO vc(rowid, vec) VALUES(2, '[-1, 0]');
SELECT rowid, round(distance, 4) FROM vc WHERE vc MATCH '[1, 0]' ORDER BY distance LIMIT 2;
")
check "cosine: 0 and 2" "1|0.0
2|2.0" "$OUT"

# The self-distance row can read ~5e-4..1e-3 depending on the build CPU's
# rsqrt codegen (see the note at the top), so snap it to 0.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE vn USING ngt(dim=2, distance='normalized-l2');
INSERT INTO vn(rowid, vec) VALUES(1, '[1, 0]');
INSERT INTO vn(rowid, vec) VALUES(2, '[0, 1]');
SELECT rowid, CASE WHEN distance < 0.005 THEN 0.0 ELSE round(distance, 6) END
  FROM vn WHERE vn MATCH '[1, 0]' ORDER BY distance LIMIT 2;
")
check "normalized-l2: 0 and sqrt(2)" "1|0.0
2|1.414214" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE vl USING ngt(dim=2, distance='l1');
INSERT INTO vl(rowid, vec) VALUES(1, '[1, 0]');
INSERT INTO vl(rowid, vec) VALUES(2, '[1, 1]');
SELECT rowid, round(distance, 6) FROM vl WHERE vl MATCH '[2, 0]' ORDER BY distance LIMIT 2;
")
check "l1 distances" "1|1.0
2|2.0" "$OUT"

# -----------------------------------------------------------------------
echo "== error handling =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=3);
INSERT INTO v(vec) VALUES(randomblob(16));
")
check_match "wrong blob size rejected" "vector blob must be exactly 12 bytes" "$OUT"

OUT=$(run_sql "$DB1" "INSERT INTO v(vec) VALUES('[1, 2, abc]');")
check_match "malformed text rejected" "cannot parse vector text" "$OUT"

OUT=$(run_sql "$DB1" "INSERT INTO v(vec) VALUES(1.5);")
check_match "scalar rejected on dim>1" "scalar value can only be used for dim=1" "$OUT"

OUT=$(run_sql "$DB1" "INSERT INTO v(rowid, vec) VALUES(1, '[1, 2, 3]'); INSERT INTO v(rowid, vec) VALUES(1, '[4, 5, 6]');")
check_match "duplicate rowid rejected" "rowid 1 already exists" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt();")
check_match "missing dim rejected" "dim=N argument is required" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt(dim=2, foo=1);")
check_match "unknown argument rejected" "unknown argument" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt(dim=2, distance='manhattan');")
check_match "unknown distance rejected" "unknown distance" "$OUT"

# -----------------------------------------------------------------------
echo "== schema details =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=2);
SELECT group_concat(name, ',') FROM pragma_table_xinfo('v') WHERE hidden = 0;
SELECT count(*) FROM pragma_table_xinfo('v') WHERE hidden = 1;
SELECT ngt_version() LIKE 'sqlite-ngt %';
")
check "public/hidden columns; ngt_version" "vec,distance
3
1" "$OUT"

# -----------------------------------------------------------------------
echo "== custom vector column name (FTS5-style args) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE docs USING ngt(embedding, dim=3, distance='l2');
INSERT INTO docs(rowid, embedding) VALUES(1, '[1, 0, 0]'), (2, '[0, 1, 0]');
SELECT rowid, round(distance, 6) FROM docs WHERE embedding MATCH '[1, 0, 0]' ORDER BY distance LIMIT 2;
SELECT rowid FROM docs WHERE docs MATCH '[0, 1, 0]' ORDER BY distance LIMIT 1;
SELECT group_concat(name, ',') FROM pragma_table_xinfo('docs') WHERE hidden = 0;
")
check "custom column name; both MATCH forms" "1|0.0
2|1.414214
2
embedding,distance" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM docs ORDER BY rowid;")
check "custom name persists across reopen" "1
2" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt(a, b, dim=2);")
check_match "second positional column rejected" "only one vector column" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt(distance, dim=2);")
check_match "reserved column name rejected" "may not be named" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt(w, dim=2);")
check_match "table-name collision rejected" "may not be named" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE w USING ngt('bad name', dim=2);")
check_match "invalid identifier rejected" "invalid vector column name" "$OUT"

# -----------------------------------------------------------------------
echo "== bulk insert + immediate search (delta merge) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=3);
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x < 500)
INSERT INTO v(rowid, vec) SELECT x, json_array(x, 0, 0) FROM c;
SELECT rowid, round(distance, 6) FROM v WHERE v MATCH '[100.5, 0, 0]' AND k = 1;
DELETE FROM v WHERE rowid = 100;
SELECT rowid, round(distance, 6) FROM v WHERE v MATCH '[100.5, 0, 0]' AND k = 1;
")
check "delta rows found; deleted row absent" "100|0.5
101|0.5" "$OUT"

# -----------------------------------------------------------------------
echo "== larger index: recall of graph search =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE v USING ngt(dim=8);
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x < 2000)
INSERT INTO v(rowid, vec) SELECT x,
  json_array((x%17)/17.0, (x%19)/19.0, (x%23)/23.0, (x%29)/29.0,
             (x%31)/31.0, (x%37)/37.0, (x%41)/41.0, (x%43)/43.0) FROM c;
DELETE FROM v WHERE rowid = 42;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x < 20)
INSERT INTO v(rowid, vec) SELECT 10000+x, json_array(1,1,1,1,1,1,1,1) FROM c;
SELECT count(*) FROM (SELECT rowid FROM v WHERE v MATCH '[1,1,1,1,1,1,1,1]' AND k = 20)
WHERE rowid BETWEEN 10001 AND 10020;
")
check "freshly inserted rows fully found in top-k" "20" "$OUT"

# -----------------------------------------------------------------------
echo "== table-valued-function form (vec1-compatible) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE t USING ngt(dim=3);
INSERT INTO t(rowid, vec) VALUES(1, '[0, 0, 0]'), (2, '[1, 0, 0]'), (3, '[2, 0, 0]'), (4, '[3, 0, 0]');
SELECT rowid, round(distance, 4) FROM t('[0.1, 0, 0]', '{K: 3}');
")
check "TVF: K selects the result count" "1|0.1
2|0.9
3|1.9" "$OUT"

OUT=$(run_sql "$DB1" "SELECT count(*) FROM t('[0.1, 0, 0]');")
check "TVF: no params means default k (whole table here)" "4" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0.1, 0, 0]') LIMIT 2;")
check "TVF: LIMIT sizes the search" "1
2" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0.1, 0, 0]', '{K: 2}') LIMIT 99;")
check "TVF: K beats LIMIT" "1
2" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t(x'0000803f0000000000000000', '{K: 1}');")
check "TVF: blob vector argument" "2" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0.1, 0, 0]', '{K: 3}') LIMIT 2 OFFSET 1;")
check "TVF: OFFSET window" "2
3" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[1, 0, 0]', '{K: 2}') ORDER BY distance;")
check "TVF: ORDER BY distance" "2
1" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[1, 0, 0]', '{K: 1, epsilon: 1.0}');")
check "TVF: epsilon option accepted" "2" "$OUT"

OUT=$(run_sql "$DB1" "SELECT count(*) FROM t WHERE vec = x'000000000000000000000000';")
check "WHERE vec = blob is still an equality filter" "1" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t WHERE t MATCH '[1, 0, 0]' AND k = 2;")
check "MATCH form unchanged by TVF addition" "2
1" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0,0,0]', '{foo: 1}');")
check_match "TVF: unknown option rejected" "unknown option" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0,0,0]', 42);")
check_match "TVF: non-text params rejected" "must be a string" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0,0,0]', '{K: -1}');")
check_match "TVF: negative K rejected" "non-negative" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0,0,0]', '{epsilon: 5}');")
check_match "TVF: epsilon range enforced" "between -1.0 and 1.0" "$OUT"

OUT=$(run_sql "$DB1" "SELECT rowid FROM t('[0,0,0]', 'bogus');")
check_match "TVF: malformed params rejected" "malformed option" "$OUT"

# -----------------------------------------------------------------------
echo "== index persistence (<name>_index cache) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE t USING ngt(dim=3);
INSERT INTO t(rowid, vec) VALUES(1, '[0, 0, 0]'), (2, '[1, 0, 0]'), (3, '[2, 0, 0]'), (4, '[3, 0, 0]');
SELECT rowid FROM t WHERE t MATCH '[0.1, 0, 0]' AND k = 2;
SELECT count(*), length(data) > 1000 FROM t_index;
SELECT count(*) FROM sqlite_master WHERE name IN ('t_data', 't_index');
")
check "persist: cache row written on build" "1
2
1|1
2" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT rowid, round(distance, 4) FROM t('[0.1, 0, 0]', '{K: 2}');
SELECT count(*) FROM t_index;
")
check "persist: reopened connection serves results" "1|0.1
2|0.9
1" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE t USING ngt(dim=3);
INSERT INTO t(rowid, vec) VALUES(1, '[0, 0, 0]'), (2, '[1, 0, 0]'), (3, '[2, 0, 0]'), (4, '[3, 0, 0]');
SELECT rowid FROM t WHERE t MATCH '[0.1, 0, 0]' AND k = 2;
UPDATE t_data SET vec = x'0000c03f0000000000000000' WHERE id = 3;  -- [1.5, 0, 0]
")
# A direct edit of the shadow table bypasses the in-memory mirror (same as
# before persistence existed); the reopened connection must detect the
# hash mismatch and rebuild instead of trusting the stale cache.  With the
# old (poisoned) vector still in the graph the query would return 2|0.4.
OUT2=$(run_sql "$DB1" "
SELECT rowid, round(distance, 4) FROM t('[1.4, 0, 0]', '{K: 2}');
")
check "persist: direct shadow edit rebuilds (no poisoned cache)" "1
2
3|0.1
2|0.4" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "
INSERT INTO t(vec) VALUES('[1.45, 0, 0]');
SELECT rowid, round(distance, 4) FROM t('[1.4, 0, 0]', '{K: 2}');
")
check "persist: delta rows merge onto the cached graph" "5|0.05
3|0.1" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE r USING ngt(dim=2, rebuild=2);
BEGIN;
INSERT INTO r(rowid, vec) VALUES(1, '[0, 0]'), (2, '[1, 0]'), (3, '[2, 0]');
SELECT rowid FROM r WHERE r MATCH '[0.1, 0]' AND k = 2;
SELECT count(*) FROM r_index;
ROLLBACK;
SELECT count(*) FROM r;
SELECT count(*) FROM r_index;
SELECT count(*) FROM sqlite_master WHERE name IN ('r_data', 'r_index');
")
check "persist: rollback discards rows and the cache row" "1
2
1
0
0
2" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE u USING ngt(dim=2);
INSERT INTO u(rowid, vec) VALUES(1, '[1, 0]');
SELECT rowid FROM u WHERE u MATCH '[1, 0]' AND k = 1;
SELECT count(*) FROM u_index;
ALTER TABLE u RENAME TO w;
SELECT name FROM sqlite_master WHERE name LIKE 'w_%' ORDER BY name;
SELECT rowid FROM w WHERE w MATCH '[1, 0]' AND k = 1;
DROP TABLE w;
SELECT count(*) FROM sqlite_master WHERE name LIKE 'w_%';
")
check "persist: rename moves, drop removes both shadow tables" "1
1
w_data
w_index
1
0" "$OUT"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE p USING ngt(dim=2, persist=0);
INSERT INTO p(rowid, vec) VALUES(1, '[0, 0]'), (2, '[1, 0]');
SELECT rowid FROM p WHERE p MATCH '[0.1, 0]' AND k = 2;
SELECT count(*) FROM p_index;
")
check "persist=0: no cache row is written" "1
2
0" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE q USING ngt(dim=2, persist=yes);")
check_match "persist: invalid value rejected" "persist must be 0 or 1" "$OUT"

# A table created by an older version has no _index table: drop it behind
# the module's back and make sure the module quietly runs without it.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE o USING ngt(dim=2);
INSERT INTO o(rowid, vec) VALUES(1, '[0, 0]'), (2, '[1, 0]');
SELECT rowid FROM o WHERE o MATCH '[0.1, 0]' AND k = 2;
DROP TABLE o_index;
SELECT rowid, round(distance, 4) FROM o('[0.1, 0]', '{K: 2}');
")
OUT2=$(run_sql "$DB1" "
SELECT count(*) FROM sqlite_master WHERE name = 'o_index';
SELECT rowid, round(distance, 4) FROM o('[0.1, 0]', '{K: 2}');
")
check "persist: missing _index table degrades gracefully" "1
2
1|0.1
2|0.9
0
1|0.1
2|0.9" "$OUT
$OUT2"

# Multi-connection: a second connection must pick up the first one's
# committed inserts (PRAGMA data_version polling) and its rebuild must
# leave a valid cache for a third connection.
rm -f "$DB1"
OUT=$("$SQLITE" "$DB1" <<EOF 2>&1
.load $NGT_SO
CREATE VIRTUAL TABLE m USING ngt(dim=2);
INSERT INTO m(rowid, vec) VALUES(1, '[0, 0]'), (2, '[1, 0]');
SELECT rowid FROM m WHERE m MATCH '[0.1, 0]' AND k = 2;
.connection 1
.open $DB1
.load $NGT_SO
SELECT rowid, round(distance, 3) FROM m('[0.1, 0]', '{K: 2}');
.connection 0
INSERT INTO m(vec) VALUES('[0.9, 0]');
.connection 1
SELECT rowid, round(distance, 3) FROM m('[0.85, 0]', '{K: 3}');
EOF
)
OUT2=$(run_sql "$DB1" "
SELECT rowid, round(distance, 3) FROM m('[0.85, 0]', '{K: 3}');
SELECT count(*), length(data) > 0 FROM m_index;
")
check "persist: multi-connection visibility and cache chain" "1
2
1|0.1
2|0.9
3|0.05
2|0.15
1|0.85
3|0.05
2|0.15
1|0.85
1|1" "$OUT
$OUT2"

# -----------------------------------------------------------------------
echo "== graph=snng =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE s USING ngt(dim=3, graph='snng');
INSERT INTO s(rowid, vec) VALUES(1, '[0, 0, 0]'), (2, '[1, 0, 0]'), (3, '[2, 0, 0]'), (4, '[3, 0, 0]');
SELECT rowid, round(distance, 4) FROM s('[0.1, 0, 0]', '{K: 2}');
SELECT count(*) FROM s_index;
")
OUT2=$(run_sql "$DB1" "
SELECT rowid, round(distance, 4) FROM s('[0.1, 0, 0]', '{K: 2}');
SELECT count(*) FROM s_index;
")
check "graph=snng: build, persist, reopen" "1|0.1
2|0.9
1
1|0.1
2|0.9
1" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE q USING ngt(dim=2, graph='bogus');")
check_match "graph=snng: invalid value rejected" "graph must be snng" "$OUT"

# -----------------------------------------------------------------------
echo "== edge_size (search-side knobs) =="

rm -f "$DB1"
# A 1-D line: exact top-2 of [0.5] is rowids 1,2.  Distance == |x - 0.5|.
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE e USING ngt(dim=1);
INSERT INTO e(rowid, vec) VALUES(1, '[0]'), (2, '[1]'), (3, '[2]'), (4, '[3]'), (5, '[4]');
SELECT group_concat(rowid) FROM (SELECT rowid FROM e('[0.4]', '{K: 2}'));
")
check "edge_size: default finds exact top-2" "1,2" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT group_concat(rowid) FROM (SELECT rowid FROM e('[0.4]', '{K: 2, edge_size: 0}'));
")
check "edge_size: 0 (unlimited) matches default" "1,2" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT count(*) FROM (SELECT rowid FROM e('[0.4]', '{K: 2, edge_size: 1}'));
")
check "edge_size: 1 (heavy cap) still returns k rows" "2" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT count(*) FROM (SELECT rowid FROM e('[0.4]', '{K: 2, edge_size: -2}'));
")
check "edge_size: -2 (dynamic) still returns k rows" "2" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT count(*) FROM (SELECT rowid FROM e('[0.4]', '{K: 2, edge_size: -3}'));
")
check_match "edge_size: -3 rejected" "edge_size must be an integer" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT count(*) FROM (SELECT rowid FROM e('[0.4]', '{K: 2, bogus: 1}'));
")
check_match "edge_size: unknown option still rejected" "unknown option" "$OUT"

# Module-level default via edgesearch, incl. prf roundtrip through reopen.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE s USING ngt(dim=1, edgesearch=2, edgebase=10, edgerate=10);
INSERT INTO s(rowid, vec) VALUES(1, '[0]'), (2, '[1]'), (3, '[2]'), (4, '[3]');
SELECT count(*) FROM (SELECT rowid FROM s('[0.4]', '{K: 2}'));
")
OUT2=$(run_sql "$DB1" "
SELECT count(*) FROM (SELECT rowid FROM s('[0.4]', '{K: 2}'));
")
check "edgesearch: module arg + persist + reopen" "2
2" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE b USING ngt(dim=1, edgesearch=-1);")
check_match "edgesearch: negative rejected" "edgesearch must be a non-negative integer" "$OUT"

# -----------------------------------------------------------------------
echo "== build params (edges/multiplier/radius) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE b USING ngt(dim=1, edges=2, minedges=1, maxedges=4, multiplier=2.0, radius=1.2);
INSERT INTO b(rowid, vec) VALUES(1, '[0]'), (2, '[1]'), (3, '[2]'), (4, '[3]'), (5, '[4]');
SELECT group_concat(rowid) FROM (SELECT rowid FROM b('[0.4]', '{K: 2, epsilon: 1.0}'));
")
OUT2=$(run_sql "$DB1" "
SELECT group_concat(rowid) FROM (SELECT rowid FROM b('[0.4]', '{K: 2, epsilon: 1.0}'));
")
check "build params: custom knobs build, search, persist" "1,2
1,2" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE s USING ngt(dim=1, graph='snng', edges=3);
INSERT INTO s(rowid, vec) VALUES(1, '[0]'), (2, '[1]'), (3, '[2]'), (4, '[3]'), (5, '[4]');
SELECT count(*) FROM (SELECT rowid FROM s('[0.4]', '{K: 2, epsilon: 1.0}'));
")
check "build params: snng with custom edges" "2" "$OUT"

for bad in "edges=0" "minedges=-1" "maxedges=0" "multiplier=-1" "radius=0" "multiplier=abc"; do
  OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, $bad);")
  check_match "build params: $bad rejected" "ngt:" "$OUT"
done

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, minedges=5, maxedges=3);")
check_match "build params: maxedges < minedges rejected" "maxedges must be >= minedges" "$OUT"

# -----------------------------------------------------------------------
echo "== optimize (ANNG -> ONNG via GraphOptimizer) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE o USING ngt(dim=1, optimize=1);
INSERT INTO o(rowid, vec) WITH seq AS (SELECT 1 AS i UNION ALL SELECT i+1 FROM seq WHERE i < 24)
 SELECT i, '[' || (i-1) || ']' FROM seq;
SELECT group_concat(rowid) FROM (SELECT rowid FROM o('[11.4]', '{K: 2, epsilon: 1.0}'));
SELECT count(*) FROM o_index;
")
OUT2=$(run_sql "$DB1" "
SELECT group_concat(rowid) FROM (SELECT rowid FROM o('[11.4]', '{K: 2, epsilon: 1.0}'));
")
check "optimize: build, search, persist, reopen" "12,13
1
12,13" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE f USING ngt(dim=1, optimize=1);
INSERT INTO f(rowid, vec) VALUES(1, '[0]'), (2, '[1]');
SELECT count(*) FROM (SELECT rowid FROM f('[0.2]', '{K: 1}'));
")
check "optimize: tiny table stays searchable (fallback ok)" "1" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, optimize=2);")
check_match "optimize: invalid value rejected" "optimize must be 0 or 1" "$OUT"

# -----------------------------------------------------------------------
echo "== osnng (SNNG base + GraphOptimizer) =="

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE o USING ngt(dim=1, graph='osnng', edges=3);
INSERT INTO o(rowid, vec) WITH seq AS (SELECT 1 AS i UNION ALL SELECT i+1 FROM seq WHERE i < 24)
 SELECT i, '[' || (i-1) || ']' FROM seq;
SELECT group_concat(rowid) FROM (SELECT rowid FROM o('[11.4]', '{K: 2, epsilon: 1.0}'));
SELECT count(*) FROM o_index;
")
OUT2=$(run_sql "$DB1" "
SELECT group_concat(rowid) FROM (SELECT rowid FROM o('[11.4]', '{K: 2, epsilon: 1.0}'));
")
check "osnng: build, search, persist, reopen" "12,13
1
12,13" "$OUT
$OUT2"

OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE f USING ngt(dim=1, graph='osnng');
INSERT INTO f(rowid, vec) VALUES(1, '[0]'), (2, '[1]');
SELECT count(*) FROM (SELECT rowid FROM f('[0.2]', '{K: 1}'));
")
check "osnng: tiny table stays searchable (fallback ok)" "1" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, graph='osnng', optimize=0);")
check_match "osnng: optimize=0 rejected" "graph='osnng' implies optimize" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, graph='panng');")
check_match "osnng: unknown graph rejected" "graph must be snng or osnng" "$OUT"

# -----------------------------------------------------------------------
echo "== optimize: small-table exact answers (degenerate tuner guard) =="

# NGT's optimizer tunes the dynamic search edge size over sample queries;
# on tiny tables the tune-up degenerates to (0,0), which under
# edgeSizeForSearch=-2 collapses to one edge per node and returns wrong
# nearest neighbours at K:1.  The extension detects the signature after
# optimizing and after restoring a cache, and restores sane coefficients.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE s USING ngt(dim=2, optimize=1);
INSERT INTO s(rowid, vec) WITH seq AS (SELECT 1 AS i UNION ALL SELECT i+1 FROM seq WHERE i < 10)
 SELECT i, '[' || i || ', ' || (i+1) || ']' FROM seq;
SELECT group_concat(rowid) FROM (SELECT rowid FROM s('[5, 6]', '{K: 1, epsilon: 0.3}'));
SELECT group_concat(rowid) FROM (SELECT rowid FROM s('[5, 6]', '{K: 1, epsilon: 1.0}'));
")
OUT2=$(run_sql "$DB1" "
SELECT group_concat(rowid) FROM (SELECT rowid FROM s('[5, 6]', '{K: 1, epsilon: 0.3}'));
")
check "optimize: small table K:1 exact, in-session + reopen" "5
5
5" "$OUT
$OUT2"

rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE u USING ngt(dim=2, graph='osnng', edges=4);
INSERT INTO u(rowid, vec) VALUES (1, '[1, 2]'), (2, '[2, 3]'), (3, '[3, 4]'), (4, '[4, 5]'), (5, '[5, 6]');
SELECT group_concat(rowid) FROM (SELECT rowid FROM u('[5, 6]', '{K: 1, epsilon: 0.3}'));
")
check "osnng: small table K:1 exact" "5" "$OUT"

OUT=$(run_sql "$DB1" "CREATE VIRTUAL TABLE x USING ngt(dim=1, graph='panng');")
check_match "osnng: unknown graph rejected" "graph must be snng or osnng" "$OUT"

# -----------------------------------------------------------------------
echo "== scalar functions =="

OUT=$(run_sql "$DB1" "
SELECT ngt_distance('[3, 4]', '[0, 0]');
SELECT ngt_distance('[3, 4]', '[0, 0]', 'l1');
SELECT round(ngt_distance('[1, 0]', '[0, 1]', 'angle'), 6);
SELECT round(ngt_distance('[1, 0]', '[-1, 0]', 'cosine'), 4);
SELECT round(ngt_distance('[2, 0]', '[0, 3]', 'normalized-l2'), 6);
SELECT round(ngt_distance('[1, 1]', '[2, 2]', 'cosine'), 4);
")
check "ngt_distance: metrics" "5.0
7.0
1.570796
2.0
1.414214
0.0" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT round(ngt_distance(x'0000803f00000040', '[2, 0]'), 6);
SELECT round(ngt_distance('[0, 0]', '[3, 4]', NULL), 6);
")
check "ngt_distance: blob input and NULL metric" "2.236068
5.0" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_distance('[1, 2]', '[1, 2, 3]');")
check_match "ngt_distance: dim mismatch rejected" "same number of components \((2 vs 3)\)" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_distance('[1, 2]', '[1, 2]', 'manhattan');")
check_match "ngt_distance: unknown metric rejected" "unknown distance \"manhattan\"" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_distance('[1, 2]', '[1, 2]', 5);")
check_match "ngt_distance: non-text metric rejected" "distance name must be text" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT ngt_distance(NULL, '[1, 2]');
SELECT ngt_distance('[]', '[]');
")
check_match "ngt_distance: empty vector rejected" "empty vector" "$OUT"

# ngt_distance agrees with what MATCH reports for the same pair.
rm -f "$DB1"
OUT=$(run_sql "$DB1" "
CREATE VIRTUAL TABLE sv USING ngt(dim=2);
INSERT INTO sv(rowid, vec) VALUES(1, '[3, 4]');
SELECT round(distance, 6), round(ngt_distance('[0, 0]', '[3, 4]'), 6)
FROM sv WHERE sv MATCH '[0, 0]';
")
check "ngt_distance matches MATCH distance" "5.0|5.0" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT ngt_normalize('[3, 4]');
SELECT ngt_to_text(ngt_normalize(x'0000404000008040'));
SELECT ngt_normalize(-2.0);
")
check "ngt_normalize: text, blob and number" "[0.6,0.8]
[0.6,0.8]
-1.0" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_normalize('[0, 0]');")
check_match "ngt_normalize: zero vector rejected" "cannot normalize an empty or zero vector" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT ngt_to_text('[1, 2]');
SELECT ngt_to_text(x'0000404000008040');
SELECT ngt_to_text(7);
SELECT ngt_to_blob('[1.5, -2]') = x'0000c03f000000c0';
SELECT ngt_to_text(ngt_to_blob('[0.1, 0.2]'));
")
check "ngt_to_text / ngt_to_blob round trips" "[1,2]
[3,4]
[7]
1
[0.1,0.2]" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_to_blob('abc');")
check_match "ngt_to_blob: malformed text rejected" "cannot parse vector text" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_to_text(x'123456');")
check_match "ngt_to_blob/text: bad blob size rejected" "multiple of 4 bytes" "$OUT"

OUT=$(run_sql "$DB1" "
SELECT ngt_dim('[1, 2, 3]');
SELECT ngt_dim(x'000000000000803f00000040');
SELECT ngt_dim(9);
SELECT ngt_dim('[]');
SELECT ngt_dim(NULL);
")
check "ngt_dim" "3
3
1
0" "$OUT"

OUT=$(run_sql "$DB1" "SELECT ngt_dim('abc');")
check_match "ngt_dim: invalid input rejected" "cannot parse vector text" "$OUT"

# -----------------------------------------------------------------------
echo "== standalone CLI: statically registered extension =="
# The release CLI (make cli) links the extension in through
# sqlite3_auto_extension (the -DSQLITE_EXTRA_INIT hook in
# src/ngt_cli_init.cpp): no .load, and it works on any SQLite including
# hosts that cannot load extensions.  Built only by `make cli`, so the
# section is skipped when the binary has not been built.
if [ -x ./sqlite-ngt-cli ]; then
  cp ./sqlite-ngt-cli "$NGT_TMPDIR/sqlite-ngt-cli"
  CLI="$NGT_TMPDIR/sqlite-ngt-cli"

  run_sql_cli() {
    # Like run_sql but with no .load -- the CLI has the extension in.
    printf '%s\n' "$2" > "$TMP_SQL"
    "$CLI" "$1" ".read $TMP_SQL" 2>&1
  }

  rm -f "$DB1"
  OUT=$(run_sql_cli "$DB1" "
CREATE VIRTUAL TABLE t USING ngt(dim=3);
INSERT INTO t(rowid, vec) VALUES (1,'[1,0,0]');
")
  check "cli: create/insert with no .load" "" "$OUT"

  # A fresh process (and connection) sees the static registration too.
  OUT=$(run_sql_cli "$DB1" "
SELECT rowid, distance FROM t WHERE t MATCH '[1,0,0]' LIMIT 1;
")
  check "cli: MATCH query on a fresh connection" "1|0.0" "$OUT"

  OUT=$(run_sql_cli "$DB1" "SELECT ngt_version();")
  check_match "cli: scalar functions registered" "sqlite-ngt" "$OUT"
else
  echo "== standalone CLI: binary absent (make cli builds it), skipped =="
fi

# -----------------------------------------------------------------------
echo
echo "----------------------------------------"
if [ "$FAIL" -eq 0 ]; then
  echo "ALL $PASS TESTS PASSED"
  exit 0
else
  echo "FAILED: $FAIL / $((PASS + FAIL))"
  for n in "${FAILED_NAMES[@]}"; do printf '  - %s\n' "$n"; done
  exit 1
fi
