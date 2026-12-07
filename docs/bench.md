# Benchmark: sqlite-ngt vs vec1 (glove-100-angular)

sqlite-ngt (NGT proximity graph) is compared against vec1 (SQLite's own
`ext/vec1`, IVF) on the standard ANN-benchmarks dataset
**glove-100-angular** (GloVe Twitter, 100 dimensions, distance = cosine).
vec1 is public domain and the comparison uses its official distribution
(the sqlite-vec/vec0 sources were not used or consulted).

Reproduce with: `bench/run.sh` (includes data preparation via
`bench/prepare_glove.py`).

## Conditions

| Item | Value |
|---|---|
| Data | first **200,000** rows of the glove-100-angular train split (raw vectors, unnormalized) |
| Queries | first **300** rows of the test split, k = 10 |
| Ground truth (for recall) | cosine top-10 via numpy (same ordering as ann-benchmarks "angular") |
| Distance | NGT `distance='cosine'` / vec1 `vec1_train(v, '{"distance":"cos","nbucket":448}')` (nbucket ≈ √N, no quantization = full-precision IVF) |
| Storage | tmpfs (eliminates I/O over the 9p share) |
| Measurement | 1 run per configuration. Run-to-run variation observed at ±10-20% (QPS) |
| Environment | aarch64 VM / 2 cores / g++ 15.2 / SQLite 3.54.1 / NGT 2.9.2 / vec1 (SQLite trunk) |

QPS is the time to run the 300 queries in a single statement
(`FROM q CROSS JOIN t(q.v, …)`).
recall@10 = mean over the 300 queries of the fraction of ground truth
contained in the 10 returned rows.

> **History of a measurement bug (fixed in v0.7.0)**: the old
> `bench/run.sh` had no warm-up before the sweep, so the first timing
> batch included the `_index` cache load (~0.2s). Only the **first row of
> each sweep** was affected (the eps 0.1 row for NGT, the nprobe 0.02 row
> for vec1), and the faster the configuration, the larger the relative
> underestimation (up to ~10x). Those figures have been replaced with
> warm re-measurements. Rows from eps 0.3 on, all vec1 rows, recall,
> build times and DB sizes are from the first measurement (vec1 was
> confirmed to match on re-measurement). `bench/run.sh` itself now
> includes the warm-up.

## Results

### Search performance (recall@10 / QPS)

| engine | configuration | recall@10 % | QPS |
|---|---|---|---|
| sqlite-ngt | epsilon 0.1 | 78.8 | ~10,800 |
| sqlite-ngt | **epsilon 0.3** | **99.30** | **747.2** |
| sqlite-ngt | epsilon 0.6 | 99.97 | 77.4 |
| vec1 | nprobe 0.02 | 72.67 | 3874.9 |
| vec1 | nprobe 0.05 | 83.43 | 1566.4 |
| vec1 | nprobe 0.1 | 89.43 | 836.0 |
| vec1 | **nprobe 0.5** | **99.17** | **159.1** |
| vec1 | nprobe 448 (all) | 100.0 | 75.5 |
| brute force (no index) | full scan | 100 | 42.1 |

### Build & storage

| engine | insert s | index build s | reopen s | DB MB |
|---|---|---|---|---|
| sqlite-ngt | 5.88 | 9.06 (includes saving the 115 MB cache) | 0.245 | 212.0 (115.1 MB of it cache) |
| vec1 | 0.08 | 22.70 (train 11.24 + rebuild 11.46) | 0.003 | 91.5 |

## How to read

- **In the high-recall band sqlite-ngt wins**: at recall ≈ 99.3% it
  delivers **747 QPS vs 159 QPS (~4.7x)**. At comparable QPS (~750-840)
  recall differs by 10 points: 99.3% vs 89.4%. A proximity graph reaches
  high accuracy with fewer accesses than IVF — a structural difference
- **In the low-recall / high-throughput band sqlite-ngt also wins
  (found in the v0.7.0 re-measurement)**: NGT eps 0.1 reaches ~10,800 QPS
  (recall 78.8%), about 2.8x vec1's fastest nprobe 0.02 (3,875 QPS,
  recall 72.7%). The old figure "1,200 QPS" was an underestimation caused
  by the measurement bug — vec1 was never ahead, even in the first
  version. edge_size (v0.5.0) and ONNG (v0.7.0) push this further to
  13k–19k QPS (see below)
- **Pushing toward exact, both plateau at roughly twice brute force**
  (75-77 QPS vs 42). Graph and IVF alike operate at a point "one step
  short of exact"
- **Building is 1.5x faster for sqlite-ngt** (14.9s vs 22.8s). vec1's
  insert itself is nearly free (blob append only) but train + rebuild is
  heavy. NGT pays analysis cost per insert; building is a single
  createIndex
- **Reopening is overwhelmingly faster for vec1** (3ms vs 245ms). vec1
  reads only the pages it needs, while sqlite-ngt materializes the whole
  index in memory (DatabaseType::Memory) by expanding the `_index` cache
  (115 MB). Even so, going from "9 s rebuild" to "0.25 s reopen" matters
  a lot
- **The DB is more compact with vec1** (91.5 MB vs 212 MB). NGT's
  ~120 MB difference is a rebuildable cache; `DELETE FROM t_index`
  reclaims it immediately (back to the raw ~91 MB)

## Fairness notes

- Both configurations lean on defaults (NGT: default graph parameters,
  vec1: no quantization, nbucket √N). Adding PQ/OPQ to vec1 would change
  its speed/size (recall would drop)
- NGT's epsilon is the search-range expansion ratio for cosine distance:
  0.3 is nearly exact, and ≥0.6 degenerates into sweeping all points in
  near-ascending order
- QPS includes the SQL shell's single-statement overhead (batch CTAS
  drive of the 300 queries). Assume ±10-20% run-to-run variance; compare
  trends and orders of magnitude
- recall can wobble ±0.1 points due to float32 ties

## Additional evaluation: graph type ANNG vs SNNG (v0.4.0)

SNNG (a seed-node graph that prunes edges at insert time; the NGT
CLI-compliant recipe: `edgeSizeForCreation=100` + `searchMultiplier=4.5`),
selectable with the `graph='snng'` module argument, was measured under
identical conditions (`bench/run.sh` + `NGT_ONLY=1`). vec1 and brute
force are omitted (same results as the previous section).

### Results (first run + re-measurement under low load)

After the first measurement, suspecting background-load effects, the
three engines (ANNG/vec1/SNNG) were re-measured under low load with the
same script. The table shows the range of the two runs.

| Item | ANNG (default) | SNNG |
|---|---|---|
| insert s | 5.9–6.4 | 5.7–6.2 |
| graph build s | 9.9–12.0 | **419–506 (40–42x)** |
| reopen s | 0.25–0.36 | 0.60–0.95 |
| DB MB | 212.0 (cache 115.1) | **471.3 (cache 362.1)** |
| epsilon 0.1 | 78.8% @ ~10,800 QPS (*) | 98.2% @ ~2,880 QPS (*) |
| epsilon 0.3 | 98.9–99.4% @ 691–746 QPS | 100% @ 230–243 QPS |
| epsilon 0.6 | 99.9–100% @ 74–77 QPS | 100% @ 45 QPS |

(*) Only the eps 0.1 rows hold the warm re-measured values from v0.7.0
(measurement-bug fix, see the note at the top). The old figures were
ANNG 79–80% @ 972–1097 / SNNG 98.2% @ 283–402.

recall and DB size matched almost exactly across the two runs (DB size
is fully deterministic). QPS, however, moved between runs (SNNG eps 0.1:
283 → 402). The first run coincided with background load (5/15-minute
load averages of 1.3–1.5), and **the cache load included in the first
batch (~0.2s, discovered in v0.7.0)** also contributed to the eps 0.1
underestimation. The conclusions on recall, build-time orders of
magnitude and sizes are stable.

### How to read

- **The practical recall band (~99%) still favors ANNG (unchanged)**:
  ANNG eps 0.3 gives 691–746 QPS @ 98.9–99.4%, while SNNG eps 0.1 gives
  ~2,880 QPS @ 98.2%. ANNG is ~3.8x faster
- **The near-exact band (100%) favors SNNG (corrected from the first
  report)**: SNNG eps 0.3 gives 100% @ 230–243 QPS. Matching that with
  ANNG requires eps 0.6–1.0 and drops to 74–77 QPS (~3x difference),
  against brute force at 41–42 QPS (~6x). The first report's "SNNG loses
  on every axis" overlooked this band
- **The build cost and size penalties are unchanged**: build 40–42x
  (7 min vs 10 s), DB 2.2x (a directed graph keeps in-edges too), reopen
  2.4–3.8x slower
- Insert time itself is about the same (~6 s) — the entire difference
  concentrates in `createIndex`

### Conclusions

- For the practical recall band (90–99.5%): **the default ANNG is
  recommended** (unchanged). Faster, cheaper to build, smaller
- For workloads that need near-exact (≥99.9%) (deduplication,
  verification): SNNG is the only option with reasonable speed — but only
  if you accept the price of a 7-minute build and a 2.2x DB. Its
  position is revised from "experimental feature" to "an option for
  exact use cases"
- Note that the SNNG/ONNG family's strengths assume batch building plus
  offline optimization via `GraphOptimizer`; the incremental-insert path
  (this implementation) may not enjoy those benefits

## Additional evaluation: search-side parameter edge_size (v0.5.0)

Origin: the NGT CLI defaults `EdgeSizeForSearch = 40` (max edges followed
per node) at index creation, but this extension searched with the
Property default of 0 (unlimited), i.e. **searching harder than stock
NGT**. v0.5.0 added the TVF argument `edge_size` and the module arguments
`edgesearch` / `edgebase` / `edgerate`, swept on a 200k ANNG index (a
search-side knob; no rebuild required).

`edge_size`: `0` = unlimited (previous behavior) / `-1` = module default /
`>0` = cap / `-2` = dynamic (`edgebase + 10^(epsilon × edgerate)`).

### Sweep results (ANNG, epsilon × edge_size)

| epsilon | edge_size | recall@10 % | QPS |
|---|---|---|---|
| 0.1 | unlimited | 78.8–80.2 | ~10,800 (* re-measured) |
| 0.1 | 64 | 75.1 | ~12,800 |
| 0.1 | 32 | 68.9 | ~16,600 |
| 0.1 | 16 | 55.3 | ~23,200 |
| 0.3 | unlimited | 98.9–99.4 | ~700–780 |
| 0.3 | 64 | 98.7 | ~890 |
| 0.3 | 40 | 98.2 | ~1,000–1,050 |
| 0.3 | 32 | 97.9 | ~1,100–1,160 |
| 0.3 | 16 | 93.8 | ~1,690 |
| 0.6 | unlimited / 32 | 99.9 | ~77–86 |

Dynamic mode (`edge_size = -2`):

- Defaults (edgebase=30, edgerate=20): at eps 0.1 the cap is 130 →
  77.9% @ ~11,700 QPS. From eps 0.3 on, 10^(eps×20) becomes astronomically
  large, i.e. effectively unlimited
- With `edgebase=10, edgerate=5` the cap **scales automatically with
  epsilon** (13 / 42 / ∞ at eps 0.1/0.3/0.6): 46.7% @ ~27,000–30,000 QPS /
  98.8% @ ~1,010 QPS / 100% @ ~69 QPS. The advantage: one epsilon spans
  both bands

### How to read

- **The practical band (~99%) is ~1.5x faster**: eps 0.3 + edge_size 32
  gives 97.9% @ ~1,100–1,160 QPS (unlimited: 98.9% @ ~750). Traded for
  −1 point of recall. With edge 40: 98.2% @ ~1,000
- **vec1's high-throughput advantage disappeared**: vec1's fastest point
  in the old results was 73% @ ~3,950 QPS, but ANNG eps 0.1 + edge_size
  64/32 gives 75.1% @ ~12,800 / 68.9% @ ~16,600 — **about 3–4x ahead**.
  Above ~89% recall (e.g. eps 0.3 + edge 32: 97.9% @ ~1,100) sqlite-ngt
  beats vec1 as well
- **The exact band is unchanged**: from eps 0.6 on, edge reduction has no
  effect (the search width itself is the bottleneck). SNNG's 100% @
  230–243 QPS remains the fastest exact option
- recall degrades monotonically (gracefully) with the cap, so an app can
  pick its recall/QPS point with the single knob `edge_size`. Per-rowid
  correctness (delta merge, deleted-row skip) is unaffected by the cap

### Measurement caveats

- The first batch of a sweep includes the `_index` cache load (~0.2s /
  115 MB). The faster the configuration, the larger the relative
  underestimation (eps 0.1 unlimited was displayed at ~1/10 of its true
  performance). Since v0.7.0 `bench/run.sh` has a built-in warm-up batch;
  even for manual sweeps, always run a throwaway query batch first
- The dynamic mode's default (rate 20) is effectively unlimited at
  eps ≥ 0.3. Beware that it does nothing by default (lower `edgerate` to
  ~5 to make it bite)

## Additional evaluation: build-side parameters edges / multiplier (v0.6.0)

v0.6.0 turned the build-side parameters into module arguments: `edges`
(edgeSizeForCreation — neighbors connected at insert), `minedges` /
`maxedges` (degree bounds, the SNNG pruning targets), `multiplier`
(searchMultiplier — expansion of the insertion search), `radius`
(insertionRadiusCoefficient). Unspecified, ANNG uses the NGT defaults
(10/10/300/0) and SNNG uses the NGT CLI recipe (100 × 4.5); `radius`
defaults to 1.0 (insertion-search epsilon 0, see ngt_defaults.h). All
numbers in this document were measured with the earlier default 1.1
(insertion-search epsilon 0.1), reproducible via
`NGT_EXTRA="radius = 1.1"`. User-specified values always win.
Reproduce with `NGT_EXTRA="edges = 20"` etc. in `bench/run.sh`.

### Results (200k glove-100, sweeping edges)

| graph | edges | build s | DB MB (cache) | eps 0.1 (*) | eps 0.3 |
|---|---|---|---|---|---|
| ANNG | 10 (default) | 9.9–12.0 | 212.0 (115.1) | 78.8% @ ~10,800 | 98.9–99.4% @ ~750 |
| ANNG | 20 | 22.0 | 244.1 (145.6) | **88.3% @ ~6,500** | **99.9% @ 467** |
| SNNG | 30 | 127.9 | 318.6 (216.6) | 94.5% @ ~4,770 | **100% @ 332** |
| SNNG | 100 (CLI recipe) | 419–506 | 471.3 (362.1) | 98.2% @ ~2,880 | 100% @ 230–243 |

(*) Only the eps 0.1 column holds the warm re-measured values from
v0.7.0 (measurement-bug fix, see the note at the top).

### How to read

- **ANNG edges=20 is the sweet spot that widens the recall band**:
  eps 0.1 gives 88.3% @ ~6,500 (default: 78.8% @ ~10,800 — +9.5pt recall
  in exchange for 1.66x slower). Its home turf is eps 0.3:
  **99.9% @ 467 QPS** — reaching 99.9% on the default graph requires
  eps 0.6 and drops to 64–77 QPS, so it is **~6–7x faster**. The
  near-exact band (99.9%) can be covered by ANNG alone. The price: 2x
  build, +15% DB
- **SNNG's CLI recipe (100) is overkill on this dataset**: with edges=30
  the build is 3.3–4x faster (128s vs 419–506s), the DB 1.5x smaller, and
  the exact band is actually faster (100% @ 332 vs 230–243 QPS — a
  sparser graph needs shallower searches). eps 0.1 recall drops
  98.2% → 94.5%, but otherwise nothing is worse than the recipe
- **Build time and DB size are near-monotonic in edges**: 10 → 20 → 30 →
  100 maps to 10–12s → 22s → 128s → 419–506s and 212 → 244 → 319 →
  471 MB. Choose edges from the recall requirement and the build budget
- `multiplier` / `radius` / `minedges` / `maxedges` stay at defaults (not
  swept) — additional knobs for tuning SNNG's pruning bounds

### Choosing a configuration (200k glove-100, as of v0.8.0)

| Use case | Recommended | Performance |
|---|---|---|
| High throughput (~69-81%) | **ONNG (`optimize=1`)** @ eps 0.1/0.15 | 21,580 / 10,741 QPS (no parameters) |
| ~90% | **OSNNG30** @ eps 0.1 | 90.6% @ ~8,100 (beats e20's 88.3% @ 6,925 in both recall and QPS) |
| ~95% | **OSNNG100** @ eps 0.1 | 94.8% @ ~5,500 (beats SNNG30's 94.5% @ 4,907) |
| ~98% | SNNG100 @ eps 0.1 / OSNNG30 @ eps 0.15 | 98.2% @ 2,892 / 97.8% @ 3,544 |
| 99.5-99.9% | **OSNNG30** @ eps 0.2 | 99.6% @ ~1,530 (3.3x e20 eps 0.3 = 99.9% @ 463) |
| 100% | **OSNNG30** @ eps 0.3 | 100% @ ~430 (1.3x SNNG30's 341) |
| Fastest build / unspecified | ANNG default / ONNG | build ~10-12s / ~34s |

The default recommendation is unchanged (ANNG edges=10): unspecified
builds are the fastest; raise `edges` / `optimize` / `graph='osnng'` once
a recall requirement appears. If using SNNG, start around `edges = 30`
rather than the recipe default (100).

## Additional evaluation: ONNG optimization (v0.7.0)

With the `optimize = 1` module argument, the built ANNG is turned into
ONNG through NGT's canonical procedure (**save → batch optimization via
`GraphOptimizer::execute` → load the optimized index and swap it in**).
It re-edges the graph + tunes the dynamic search coefficient
(`edgeSizeForSearch=-2`) + applies prefetch tuning. Object IDs survive
optimization, so the rowid↔oid map remains valid (demonstrated by recall
being computed correctly against ground truth). On failure the ANNG is
kept, best-effort (the same philosophy as persistence).

### Results (200k glove-100, `NGT_EXTRA="optimize = 1"`)

| Item | Value |
|---|---|
| build | 34.2 s (ANNG ~10 s + **GraphOptimizer ~24 s**) |
| DB | 204.5 MB (cache 107.9 MB — smaller than ANNG's 212 MB) |
| reopen | 0.218 s |
| eps 0.1 | 69.0% @ ~19,000 QPS |
| eps 0.3 | **98.77% @ ~1,030–1,080 QPS** |
| eps 0.6 | 100% @ ~81–83 QPS |

Combined with `edge_size` (the optimized index defaults to dynamic mode;
the TVF can override):

| epsilon | edge_size | recall@10 % | QPS |
|---|---|---|---|
| 0.3 | dynamic (default) | 98.77 | ~1,030 |
| 0.3 | unlimited | 99.1 | ~860 |
| 0.3 | 32 | 98.6 | ~1,130 |
| 0.1 | dynamic (default) | 69.0 | ~19,100 |
| 0.1 | 32 | 70.8 | ~17,900 |
| 0.1 | 64 | 75.3 | ~14,500 |
| 0.6 | dynamic (default) | 100.0 | ~81 |

### How to read

- **Fastest-in-class in the practical band, with no parameters**:
  eps 0.3 gives 98.77% @ ~1,030 — **~1.4x faster** than ANNG default's
  eps 0.3 (98.9% @ ~750) (recall −0.1–0.6pt). Just add `optimize = 1`
- **The fastest point of any configuration in the low-epsilon band**:
  eps 0.1 gives 69.0% @ ~19,000, beating ANNG default (78.8% @ ~10,800),
  ANNG+edge_size (13k–17k @ 69–75%) and vec1's fastest (73% @ ~3,900)
  alike. Against vec1's corner (73% @ ~3,900), ONNG+edge64 (75.3% @
  ~14,500) is **~3.7x**
- **The upside of combining `edge_size` is small**: dynamic mode is
  already well balanced. edge 32 buys ~10% more speed at eps 0.3
  (recall −0.2pt) — about that
- **The price is "~24 s of optimization after every build"**:
  GraphOptimizer's sampling loop is nearly independent of the data size —
  a ~20 s fixed cost even on tiny tables (tiny fallback verified: 2 rows
  finish instantly). Unsuitable for write-heavy tables — if used, raise
  the `rebuild` threshold to reduce the optimization frequency. For
  read-heavy workloads
- **The DB is smaller than ANNG**: re-edging sparsifies the graph
  (204.5 MB vs 212.0 MB; cache 107.9 vs 115.1 MB)
- **Small-table caveat (fixed in v0.8.1)**: NGT's optimizer tunes the
  search-side dynamic edges with sample queries; on small indexes it can
  collapse and write a "1 edge per node at every eps" property (wrongly
  answering K:1 nearest neighbors). The extension detects and repairs
  this after optimization and cache restore. The 200k numbers are
  unaffected

## Additional evaluation: OSNNG — SNNG-based ONNG (v0.8.0)

`graph='osnng'`: build an SNNG, then pass it through the same
GraphOptimizer path as `optimize=1`. The optimizer discards the object
space and then **re-selects edges and distances from the input graph to
out=10 / in=120** (`GraphReconstructor::reconstructGraph`). Since the
output's degree structure is identical to ONNG, **the only difference is
the quality of the input edge pool** — ANNG's incremental build edges
(ONNG) versus SNNG's pruned, more symmetric edges (OSNNG).

### Results (200k glove-100)

| Item | OSNNG30 (`edges=30`) | OSNNG100 (recipe) |
|---|---|---|
| build | 182.6 s | 452.8 s |
| DB | 255.7 MB (cache 156.7) | 289.8 MB (cache 189.2) |
| reopen | 0.252 s | 0.314 s |
| eps 0.1 | 90.6% @ ~8,100 | 94.8% @ ~5,500 |
| eps 0.15 | 97.8% @ ~3,540 | 99.1% @ ~2,430 |
| eps 0.2 | 99.6% @ ~1,530 | 99.8% @ ~1,130 |
| eps 0.3 | **100% @ ~430-440** | 100% @ ~341-346 |
| eps 0.6 | 100% @ ~61 | 100% @ ~57 |

Build = SNNG build + optimization pass. The optimization portion varies
with the base graph (~24 s on the ANNG base of ONNG). Estimated from the
difference against the bare base (SNNG30 128 s / SNNG100 419-506 s).

### How to read

- **The new champion of the 90–100% band**:
  - ~90%: OSNNG30 eps 0.1 = 90.6% @ ~8,100 — beats ANNG e20 (88.3% @
    6,925) in both recall and QPS, and is 1.6x ONNG eps 0.2 (same recall
    @ 5,037)
  - ~95%: OSNNG100 eps 0.1 = 94.8% @ ~5,500 — beats SNNG30 (94.5% @
    4,907)
  - 99.5-99.9%: OSNNG30 eps 0.2 = 99.6% @ ~1,530 — **3.3x** e20 eps 0.3
    (99.9% @ 463)
  - 100%: OSNNG30 eps 0.3 = **100% @ ~430** — 1.3x the previous fastest
    SNNG30 (341); OSNNG100 is ~1.4x SNNG100 (231-243)
- **The optimizer's effect can be isolated**: on the same edges=30 base,
  SNNG30 (100% @ 341) → OSNNG30 (100% @ 429) is +26%. At eps 0.1, recall
  drops 94.5% → 90.6% in exchange for 1.6x speed (the effect of
  sparsifying to 10/120). SNNG's pre-pruned edge pool pays off in the
  high-recall band
- **The low-recall band and near-full scans remain ONNG's**: ~69-81%
  belongs to ONNG (21,580 / 10,741), and at eps 0.6 ONNG (@ 82) is still
  the fastest. OSNNG is an option for the high-recall band
- **The price**: build 182.6-452.8 s (5-13x ONNG's 34.2 s), DB
  255.7-289.8 MB. Unsuitable for write-heavy tables, same as
  `optimize=1` (raise the `rebuild` threshold)
