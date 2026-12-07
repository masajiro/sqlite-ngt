#!/usr/bin/env python3
"""Build the shared benchmark dataset from ann-benchmarks glove-100-angular.

Produces one SQLite database holding data shared by all engines:

  base(id INTEGER PRIMARY KEY, v BLOB)   NBASE vectors (train[:NBASE]),
                                         100 float32 little-endian
  q(i INTEGER PRIMARY KEY, v BLOB)       NQ query vectors (test[:NQ])
  gt(qi, id)                             exact top-K per query by cosine
                                         (= ann-benchmarks "angular" ranking)

Usage: prepare_glove.py [H5FILE] [OUTDB] [NBASE] [NQ] [K]
"""
import h5py
import numpy as np
import sqlite3
import os
import sys

h5path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/opencode/glove-100-angular.hdf5"
outdb = sys.argv[2] if len(sys.argv) > 2 else "/tmp/opencode/bench/base.db"
nbase = int(sys.argv[3]) if len(sys.argv) > 3 else 200_000
nq = int(sys.argv[4]) if len(sys.argv) > 4 else 300
k = int(sys.argv[5]) if len(sys.argv) > 5 else 10

os.makedirs(os.path.dirname(outdb), exist_ok=True)
if os.path.exists(outdb):
    os.remove(outdb)

with h5py.File(h5path, "r") as f:
    assert f.attrs["distance"] == "angular", f.attrs["distance"]
    base = np.ascontiguousarray(f["train"][:nbase], dtype=np.float32)
    queries = np.ascontiguousarray(f["test"][:nq], dtype=np.float32)

# Exact top-K by cosine similarity.  Ranking by 1-cos ("angular") and by
# arccos(cos) is identical, so this ground truth serves both engines:
# sqlite-ngt's 'cosine'/'angle' metrics and vec1's "cos" models.
bn = base / np.linalg.norm(base, axis=1, keepdims=True)
qn = queries / np.linalg.norm(queries, axis=1, keepdims=True)
sims = qn @ bn.T                                # (nq, nbase) float32
gt = np.argpartition(-sims, k, axis=1)[:, :k]   # unsorted top-k indices

con = sqlite3.connect(outdb)
con.executescript("PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF;")
con.execute("CREATE TABLE base(id INTEGER PRIMARY KEY, v BLOB)")
con.executemany(
    "INSERT INTO base VALUES(?,?)",
    ((i + 1, base[i].tobytes()) for i in range(nbase)),
)
con.execute("CREATE TABLE q(i INTEGER PRIMARY KEY, v BLOB)")
con.executemany(
    "INSERT INTO q VALUES(?,?)",
    ((i + 1, queries[i].tobytes()) for i in range(nq)),
)
con.execute("CREATE TABLE gt(qi INTEGER, id INTEGER)")
con.executemany(
    "INSERT INTO gt VALUES(?,?)",
    ((qi + 1, int(gt[qi][j]) + 1) for qi in range(nq) for j in range(k)),
)
con.commit()
mb = os.path.getsize(outdb) / 1e6
print(f"base={nbase} queries={nq} gt top-{k} -> {outdb} ({mb:.1f} MB)")
