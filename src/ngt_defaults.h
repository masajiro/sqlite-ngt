/*
** ngt_defaults.h -- every sqlite-ngt default in one place.
**
** The NgtVtab constructor (src/ngt_internal.h) initializes its
** module-argument fields from the macros below, so changing a default
** is an edit here instead of a hunt through the extension code.  Negative values are sentinels meaning
** "defer to NGT's own default"; they are resolved when the index
** property is assembled and are not meaningful values themselves.
*/
#ifndef NGT_DEFAULTS_H
#define NGT_DEFAULTS_H

/* --- search side: how queries traverse the built graph ---------------- */

/* epsilon: how far beyond the exact neighbourhood the graph search
** explores (-1.0..1.0).  Higher = slower, more accurate.  Queries can
** override it per call via the TVF params string. */
#define NGT_DEFAULT_EPSILON    0.1

/* Number of results for MATCH when no k column, K param or LIMIT. */
#define NGT_DEFAULT_K          10

/* edgesearch: max graph edges followed per node (0 = unlimited). */
#define NGT_DEFAULT_EDGESEARCH 0

/* edgebase/edgerate: dynamic edge size for queries passing
** edge_size = -2: edges followed = base + 10^(epsilon * rate). */
#define NGT_DEFAULT_EDGEBASE   30
#define NGT_DEFAULT_EDGERATE   20

/* --- build side: how the graph is shaped at insert time --------------- */

/* radius: insertionRadiusCoefficient, the exploration coefficient of
** the insertion search -- effectively the build-time epsilon.  1.0 =
** insertion epsilon 0: an insert looks only at the exact candidate
** neighbourhood.  NGT's own default is 1.1 (insertion epsilon 0.1);
** pass radius = 1.1 to restore it.  Used by every graph type's base
** build, ONNG/OSNNG included. */
#define NGT_DEFAULT_RADIUS     1.0

/* edges/minedges/maxedges: neighbours connected per inserted node and
** the per-node degree bounds.  -1 defers to NGT's own defaults
** (ANNG: 10 edges, degree bounds 10/300). */
#define NGT_DEFAULT_EDGES     (-1)
#define NGT_DEFAULT_EDGESMIN  (-1)
#define NGT_DEFAULT_EDGESMAX  (-1)

/* multiplier: insertion-search expansion (searchMultiplier; <= 1.0
** means off).  -1 defers to NGT's default (off for ANNG). */
#define NGT_DEFAULT_MULTIPLIER (-1)

/* SNNG recipe (applied when the corresponding value above is left
** unspecified and the graph type is SNNG). */
#define NGT_SNNG_EDGES         100
#define NGT_SNNG_MULTIPLIER    4.5

/* --- table management --------------------------------------------------- */

/* rebuild: buffered rows before an incremental graph rebuild. */
#define NGT_DEFAULT_REBUILD    1000

/* persist: save the built index into the <name>_index shadow table. */
#define NGT_DEFAULT_PERSIST    1

/* optimize: run NGT's GraphOptimizer over the graph after every build
** (the ONNG path). */
#define NGT_DEFAULT_OPTIMIZE   0

/* The remaining module args default to enum values kept in
** src/ngt_internal.h: distance = 'l2' (ObjectSpace::DistanceTypeL2)
** and graph = 'anng' (GraphTypeANNG). */

#endif /* NGT_DEFAULTS_H */
