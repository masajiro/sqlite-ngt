/*
** ngt_internal.h -- shared declarations for the sqlite-ngt sources.
**
** The virtual-table state (NgtVtab) and the helpers that several source
** files call live here; each concern (vector codec, argument parsing,
** index cache, build lifecycle, cursor, DML) lives in its own .cpp file
** beside this header.  Every .cpp includes "sqlite3ext.h" and invokes
** SQLITE_EXTENSION_INIT3 (sqlite3_ngt.cpp, the entry point, uses INIT1
** and INIT2 instead) before including this header.
*/
#ifndef NGT_INTERNAL_H
#define NGT_INTERNAL_H

#include "sqlite3ext.h"

#include "NGT/Common.h"
#include "NGT/Index.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/* NGT reports progress ("Processed N objects ...") and warnings (e.g.
** "removeEdgesReliably : Warning! : No edges.") directly on stderr; errors
** surface as NGT::Exception instead.  While an NGT call runs, redirect
** file descriptor 2 to /dev/null to keep the extension quiet.  The mutex
** keeps concurrent connections' redirect windows from restoring each
** other's descriptor (dup2-based redirection is process-global).
** Defined in ngt_vector.cpp. */
extern std::mutex ngtStderrMutex;
struct NgtQuiet {
  NgtQuiet() : redirector(true) { redirector.begin(); }
  ~NgtQuiet() { redirector.end(); }
  NGT::StdOstreamRedirector redirector;
};

struct NgtVtab {
  sqlite3_vtab base;              /* Base class - must be first */
  sqlite3 *db;                    /* The database connection */
  char *zDb;                      /* Schema name ("main", "temp", ...) */
  char *zName;                    /* Virtual table name */
  char *zShadow;                  /* Shadow table name ("<name>_data") */
  char *zIdxShadow;               /* Index cache table ("<name>_index") */
  char *zVecCol;                  /* Vector column name (default "vec") */
  int dim;                        /* Vector dimension */
  NGT::ObjectSpace::DistanceType distType;  /* Distance metric */
  NGT::NeighborhoodGraph::GraphType graphType;  /* ANNG (default) or SNNG (also for
                                                   'osnng', which optimizes the built
                                                   SNNG afterwards) */
  bool osnng;                     /* graph='osnng': SNNG build + forced optimize */
  double epsilon;                 /* NGT search epsilon */
  int edgeSearch;                 /* Max edges followed per node (0 = unlimited,
                                  ** the Property default; NGT's CLI default is 40) */
  int edgeBase;                   /* Dynamic edge size base, used when edge_size=-2 */
  int edgeRate;                   /* Dynamic edge size rate, used when edge_size=-2 */
  int edges;                      /* edgeSizeForCreation (-1 = default, see below) */
  int edgesMin;                   /* minEdgeSizeForCreation (-1 = default) */
  int edgesMax;                   /* maxEdgeSizeForCreation (-1 = default) */
  double multiplier;              /* searchMultiplier (-1 = default) */
  double radius;                  /* insertionRadiusCoefficient (default 1.0 =
                                  ** insertion-search epsilon 0) */
  bool optimize;                  /* ONNG-optimize the graph after each build */
  sqlite3_int64 rebuildThreshold; /* Delta inserts before an incremental graph rebuild */
  bool persist;                   /* Index cache enabled (module arg, default on) */
  bool hasIdxTable;               /* The cache table exists in the schema */
  /* In-memory NGT index mirroring the shadow table */
  std::unique_ptr<NGT::Index> index;
  bool stale;                     /* In-memory state may diverge: reload before use */
  bool indexed;                   /* Graph built at least once */
  sqlite3_int64 nextId;           /* Rowid to assign to the next implicit insert */
  /* Rows not yet in the NGT repository (inserted since the last graph
  ** build), scanned linearly during MATCH */
  std::vector<std::pair<sqlite3_int64, std::vector<float>>> delta;
  /* Bidirectional mapping between user rowids and NGT object ids */
  std::unordered_map<sqlite3_int64, NGT::ObjectID> idToOid;
  std::unordered_map<NGT::ObjectID, sqlite3_int64> oidToId;
  /* Cached statement against the shadow table */
  sqlite3_stmt *stGetVec;         /* SELECT vec ... WHERE id=? */
  /* Change detector for other connections' commits (see ngtEnsureFresh) */
  sqlite3_stmt *stDataVersion;    /* PRAGMA <db>.data_version */
  sqlite3_int64 lastDataVersion;  /* Value observed at the last reload */

  NgtVtab()
      : base{}, db(0), zDb(0), zName(0), zShadow(0), zIdxShadow(0), zVecCol(0), dim(0),
        distType(NGT::ObjectSpace::DistanceType::DistanceTypeL2),
        graphType(NGT::NeighborhoodGraph::GraphTypeANNG),
        osnng(false),
        epsilon(NGT_DEFAULT_EPSILON),
        edgeSearch(NGT_DEFAULT_EDGESEARCH),
        edgeBase(NGT_DEFAULT_EDGEBASE), edgeRate(NGT_DEFAULT_EDGERATE),
        edges(NGT_DEFAULT_EDGES), edgesMin(NGT_DEFAULT_EDGESMIN), edgesMax(NGT_DEFAULT_EDGESMAX),
        multiplier(NGT_DEFAULT_MULTIPLIER), radius(NGT_DEFAULT_RADIUS),
        optimize(NGT_DEFAULT_OPTIMIZE),
        rebuildThreshold(NGT_DEFAULT_REBUILD), persist(NGT_DEFAULT_PERSIST),
        hasIdxTable(false), index(), stale(true),
        indexed(false), nextId(1), delta(), idToOid(), oidToId(), stGetVec(0),
        stDataVersion(0), lastDataVersion(0) {}
};

/* ---- vector codec and small helpers (ngt_vector.cpp) ---- */

char *ngtParseVectorAny(sqlite3_value *pVal, std::vector<float> &out);
char *ngtParseVector(NgtVtab *p, sqlite3_value *pVal, std::vector<float> &out);
void ngtSerializeVector(const std::vector<float> &v, std::string &out);
char *ngtDistTypeFromName(const std::string &val, NGT::ObjectSpace::DistanceType *out);
double ngtMetricDistance(NGT::ObjectSpace::DistanceType distType,
                         const std::vector<float> &q, const std::vector<float> &v);
double ngtDeltaDistance(NgtVtab *p, const std::vector<float> &q, const std::vector<float> &v);
int ngtVtabError(NgtVtab *p, const char *zWhat, const std::string &msg);
int ngtDbError(NgtVtab *p, const char *zWhat);

/* ---- shadow table access (ngt_dml.cpp) ---- */

int ngtReadVector(NgtVtab *p, sqlite3_int64 id, std::vector<float> &out);

/* ---- index cache (ngt_cache.cpp) ---- */

uint64_t ngtHashRow(uint64_t acc, sqlite3_int64 id, const float *f, int dim);
char *ngtMkTempDir(void);
void ngtRmDirRecursive(const char *zDir);
void ngtSaveIndexCache(NgtVtab *p);
void ngtFixDegenerateSearchProps(NgtVtab *p, NGT::Index *idx);
void ngtTryLoadIndexCache(NgtVtab *p, uint64_t hash);

/* ---- in-memory index lifecycle (ngt_build.cpp) ---- */

int ngtReload(NgtVtab *p);
int ngtEnsureFresh(NgtVtab *p);
int ngtEnsureSearchable(NgtVtab *p);

/* ---- argument parsing (ngt_args.cpp) ---- */

int ngtParseArgs(NgtVtab *p, int argc, const char *const *argv, char **pzErr);
char *ngtParseParams(sqlite3_value *pVal, sqlite3_int64 *pK, int *pHasK, double *pEpsilon,
                     int *pHasEpsilon, sqlite3_int64 *pEdgeSize, int *pHasEdgeSize);

/* ---- module methods defined outside sqlite3_ngt.cpp ----
** (the cursor file and the DML file; sqlite3_ngt.cpp wires them into
** ngtModule) */

int ngtBestIndex(sqlite3_vtab *pVtab, sqlite3_index_info *info);
int ngtOpen(sqlite3_vtab *pVtab, sqlite3_vtab_cursor **ppCursor);
int ngtClose(sqlite3_vtab_cursor *cur);
int ngtFilter(sqlite3_vtab_cursor *cur, int idxNum, const char *idxStr, int argc,
              sqlite3_value **argv);
int ngtNext(sqlite3_vtab_cursor *cur);
int ngtEof(sqlite3_vtab_cursor *cur);
int ngtColumn(sqlite3_vtab_cursor *cur, sqlite3_context *ctx, int iCol);
int ngtRowid(sqlite3_vtab_cursor *cur, sqlite3_int64 *pRowid);
int ngtUpdate(sqlite3_vtab *pVtab, int argc, sqlite3_value **argv, sqlite3_int64 *pRowid);
int ngtBegin(sqlite3_vtab *pVtab);
int ngtSync(sqlite3_vtab *pVtab);
int ngtCommit(sqlite3_vtab *pVtab);
int ngtRollback(sqlite3_vtab *pVtab);
int ngtSavepoint(sqlite3_vtab *pVtab, int n);
int ngtRelease(sqlite3_vtab *pVtab, int n);
int ngtRollbackTo(sqlite3_vtab *pVtab, int n);
int ngtRename(sqlite3_vtab *pVtab, const char *zNew);

#endif /* NGT_INTERNAL_H */
