/* ngt_build.cpp -- the in-memory index lifecycle: assembling the NGT
** property, (re)loading from the shadow table, flushing the delta
** buffer into the graph, incremental rebuilds and the ONNG
** optimization pass. */
#include "sqlite3ext.h"
SQLITE_EXTENSION_INIT3

#include "NGT/Index.h"
#include "NGT/GraphOptimizer.h"
#include "NGT/Version.h"

/* Every module-argument default is listed in ngt_defaults.h. */
#include "ngt_defaults.h"
#include "ngt_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

/* Assemble the NGT index property from the module-argument state. */
static void ngtMakeProperty(NgtVtab *p, NGT::Property &prop) {
  prop.setDefault();
  prop.dimension = p->dim;
  prop.objectType = NGT::ObjectSpace::ObjectType::Float;
  prop.distanceType = p->distType;
  prop.indexType = NGT::Index::Property::IndexType::GraphAndTree;
  prop.graphType = p->graphType;
  /* Search-side edge knobs.  edgeSizeForSearch 0 = unlimited (our default;
  ** NGT's command line default is 40).  The dynamic pair only matters when
  ** a query passes edge_size = -2. */
  prop.edgeSizeForSearch = p->edgeSearch;
  prop.dynamicEdgeSizeBase = p->edgeBase;
  prop.dynamicEdgeSizeRate = p->edgeRate;
  /* Build-side knobs.  Unspecified (-1) keeps NGT's own defaults for ANNG
  ** (10 edges, no insertion-search expansion) and the NGT CLI SNNG recipe
  ** (100 edges x 4.5x insertion search).  The insertion exploration
  ** coefficient has no sentinel: the default from ngt_defaults.h (1.0 =
  ** insertion-search epsilon 0) always applies.  A user-specified value
  ** always wins, for either graph type. */
  if (p->edges >= 0) prop.edgeSizeForCreation = p->edges;
  if (p->edgesMin >= 0) prop.minEdgeSizeForCreation = p->edgesMin;
  if (p->edgesMax >= 0) prop.maxEdgeSizeForCreation = p->edgesMax;
  if (p->multiplier >= 0) prop.searchMultiplier = p->multiplier;
  prop.insertionRadiusCoefficient = p->radius;
  if (p->graphType == NGT::NeighborhoodGraph::GraphTypeSNNG) {
    if (p->edges < 0) prop.edgeSizeForCreation = NGT_SNNG_EDGES;
    if (p->multiplier < 0) prop.searchMultiplier = NGT_SNNG_MULTIPLIER;
  }
}

/* --------------------------------------------------------------------- */
/* In-memory index lifecycle                                              */
/* --------------------------------------------------------------------- */

/* Read PRAGMA <db>.data_version: bumped whenever another connection
** commits to the same database file (own commits do not change it).
** The statement is prepared once and kept on the vtab. */
static int ngtReadDataVersion(NgtVtab *p, sqlite3_int64 *pVer) {
  if (p->stDataVersion == 0) {
    char *zSql = sqlite3_mprintf("PRAGMA \"%w\".data_version", p->zDb);
    if (zSql == 0) return SQLITE_NOMEM;
    int rc = sqlite3_prepare_v2(p->db, zSql, -1, &p->stDataVersion, 0);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) {
      p->stDataVersion = 0;
      return rc;
    }
  }
  int rc = sqlite3_step(p->stDataVersion);
  if (rc == SQLITE_ROW) {
    *pVer = sqlite3_column_int64(p->stDataVersion, 0);
    rc = SQLITE_OK;
  } else if (rc == SQLITE_DONE) {
    rc = SQLITE_OK;
  } else {
    /* Leave the statement ready for a retry. */
    sqlite3_reset(p->stDataVersion);
    return rc;
  }
  sqlite3_reset(p->stDataVersion);
  return rc;
}

/* (Re)load the in-memory state from the shadow table.  Used on connect
** and after a rollback or a failed write.  Nothing is inserted into the
** NGT repository here: every row goes to the delta buffer, so the first
** MATCH flushes and builds them and no row is ever left in the repository
** without its graph node (which NGT's remove() requires). */int ngtReload(NgtVtab *p) {
  NGT::Property prop;
  ngtMakeProperty(p, prop);
  try {
    p->index = std::make_unique<NGT::Index>(prop);
  } catch (NGT::Exception &err) {
    return ngtVtabError(p, "cannot create NGT index", err.what());
  }
  p->delta.clear();
  p->idToOid.clear();
  p->oidToId.clear();
  p->indexed = false;
  p->nextId = 1;

  char *zSql = sqlite3_mprintf("SELECT id, vec FROM \"%w\".\"%w\" ORDER BY id", p->zDb, p->zShadow);
  if (zSql == 0) return SQLITE_NOMEM;
  sqlite3_stmt *st = 0;
  int rc = sqlite3_prepare_v2(p->db, zSql, -1, &st, 0);
  sqlite3_free(zSql);
  if (rc != SQLITE_OK) return ngtDbError(p, "cannot load index");

  uint64_t hash = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(st, 0);
    const void *blob = sqlite3_column_blob(st, 1);
    int nByte = sqlite3_column_bytes(st, 1);
    if (nByte != p->dim * (int)sizeof(float) || blob == 0) {
      sqlite3_finalize(st);
      return SQLITE_CORRUPT_VTAB;
    }
    const float *f = (const float *)blob;
    p->delta.push_back({id, std::vector<float>(f, f + p->dim)});
    if (id >= p->nextId) p->nextId = id + 1;
    hash = ngtHashRow(hash, id, f, p->dim);
  }
  if (rc != SQLITE_DONE) {
    sqlite3_finalize(st);
    return ngtDbError(p, "cannot load index");
  }
  sqlite3_finalize(st);
  p->stale = false;
  /* Restore the graph from the persisted cache when the shadow table is
  ** unchanged since it was saved; otherwise the lazy rebuild applies. */
  ngtTryLoadIndexCache(p, hash);
  /* Baseline for the other-connections change detector.  Failures are
  ** tolerable here: ngtEnsureFresh just retries the comparison. */
  if (ngtReadDataVersion(p, &p->lastDataVersion) != SQLITE_OK) p->lastDataVersion = 0;
  return SQLITE_OK;
}

/* Bring the in-memory state up to date with the shadow table.  Besides
** the explicit staleness flag, a commit by another connection is detected
** through PRAGMA data_version and triggers a reload, so that rows
** inserted through a second connection become visible and the in-memory
** mirror never diverges from the shadow table without notice. */
int ngtEnsureFresh(NgtVtab *p) {
  if (p->stale) return ngtReload(p);
  sqlite3_int64 ver = 0;
  if (ngtReadDataVersion(p, &ver) == SQLITE_OK && ver != p->lastDataVersion) {
    return ngtReload(p);
  }
  return SQLITE_OK;
}

/* Convert the in-memory ANNG into an ONNG the way NGT intends it: save
** the graph to a temporary directory, run NGT's GraphOptimizer over it
** (batch edge reconstruction + dynamic search coefficients + prefetch
** tuning) and swap the optimized index in.  The optimizer reworks edges,
** not objects, so object ids -- and with them the rowid<->oid maps --
** survive.  Best effort like the index cache: any failure keeps the
** ANNG quietly, so the table stays searchable either way. */
static void ngtOptimizeIndex(NgtVtab *p) {
  if (p->index == 0 || p->index->getNumberOfObjects() < 2) return;
  char *zDirA = ngtMkTempDir();
  if (zDirA == 0) return;
  std::string dirA(zDirA);
  std::string dirB = dirA + "-onng"; /* must not exist: execute() requires it */
  try {
    p->index->save(dirA);
    NGT::GraphOptimizer optimizer(true /* unlog */);
    optimizer.execute(dirA, dirB);
    auto idx = std::make_unique<NGT::Index>();
    idx->open(dirB);
    ngtFixDegenerateSearchProps(p, idx.get());
    p->index = std::move(idx);
  } catch (...) {
    /* Keep the ANNG: best effort, the table stays searchable. */
  }
  ngtRmDirRecursive(dirA.c_str());
  ngtRmDirRecursive(dirB.c_str());
  sqlite3_free(zDirA);
}

/* Make sure the graph is searchable: flush the delta buffer into the
** object repository and build/rebuild the graph.  NGT's createIndex()
** only indexes objects that are not part of the graph yet, so calling it
** repeatedly is cheap.  Buffered rows stay reachable through the delta
** scan of MATCH until they are flushed. */
int ngtEnsureSearchable(NgtVtab *p) {
  if (p->indexed && p->delta.size() < (size_t)p->rebuildThreshold) return SQLITE_OK;
  std::lock_guard<std::mutex> lock(ngtStderrMutex);
  NgtQuiet quiet;
  for (const auto &d : p->delta) {
    NGT::ObjectID oid;
    try {
      oid = (NGT::ObjectID)p->index->insert(d.second);
    } catch (NGT::Exception &err) {
      p->stale = true;
      return ngtVtabError(p, "cannot insert vector", err.what());
    }
    p->idToOid[d.first] = oid;
    p->oidToId[oid] = d.first;
  }
  p->delta.clear();
  if (p->index->getNumberOfObjects() > 0) {
    try {
      p->index->createIndex();
    } catch (NGT::Exception &err) {
      p->stale = true;
      return ngtVtabError(p, "cannot build NGT graph", err.what());
    }
  }
  p->indexed = true;
  if (p->optimize) ngtOptimizeIndex(p);
  /* The delta buffer is empty and the graph mirrors the shadow table:
  ** the right moment to persist the index (best effort). */
  ngtSaveIndexCache(p);
  return SQLITE_OK;
}
