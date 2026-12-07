/* ngt_cursor.cpp -- query execution: the column/plan layout shared by
** xBestIndex and xFilter, the kNN search over the graph plus the delta
** buffer, and the cursor methods (open/close/filter/next/eof/column/
** rowid). */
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

/* Virtual table columns.  The first two (hidden) columns are the
** table-valued-function argument slots: SQLite passes the arguments of
** "FROM t(:vec, :params)" as EQ constraints on the left-most columns. */
#define NGT_COL_QUERY    0   /* HIDDEN: column named like the table; holds the
                              ** query vector for both "WHERE <table> MATCH ?"
                              ** (FTS5 convention) and the TVF first argument */
#define NGT_COL_PARAMS   1   /* HIDDEN: TVF second argument '{K:10, epsilon:0.1}' */
#define NGT_COL_VEC      2   /* vector: blob (float32*dim) on read, blob or text on write */
#define NGT_COL_DISTANCE 3   /* distance to the MATCH query; NULL outside MATCH queries */
#define NGT_COL_K        4   /* HIDDEN: requested number of results */
#define NGT_NCOLUMN      5

/* idxStr characters describing the xFilter argv layout */
#define NGT_PLAN_MATCH  'm'
#define NGT_PLAN_QUERY  'q'   /* EQ on the query column (TVF first argument) */
#define NGT_PLAN_PARAMS 'p'   /* EQ on the params column (TVF second argument) */
#define NGT_PLAN_K      'k'
#define NGT_PLAN_LIMIT  'l'
#define NGT_PLAN_OFFSET 'o'

struct NgtCursor {
  sqlite3_vtab_cursor base;       /* Base class - must be first */
  int mode;                       /* 0: full scan, 1: MATCH (knn) */
  int eof;
  /* scan mode */
  sqlite3_stmt *stScan;           /* Owned scan statement */
  sqlite3_int64 rowid;            /* Current user rowid */
  /* match mode */
  struct MatchResult {
    sqlite3_int64 rowid;        /* user rowid */
    double distance;
  };
  std::vector<MatchResult> results;
  size_t pos;

  NgtCursor() : base{}, mode(0), eof(1), stScan(0), rowid(0), results(), pos(0) {}
};

/* User rowid for an object id. */
static sqlite3_int64 ngtOidToRowid(NgtVtab *p, NGT::ObjectID oid) {
  auto it = p->oidToId.find(oid);
  return it != p->oidToId.end() ? it->second : 0;
}

/* --------------------------------------------------------------------- */
/* Search                                                                 */
/* --------------------------------------------------------------------- */

/* Run a k-nearest-neighbour search.  Combines the NGT graph search with a
** linear scan over not-yet-flushed ("delta") rows so that recently
** inserted rows are always found.  `kTotal` is the number of results to
** produce (LIMIT + OFFSET when applicable).  `epsilon` is the NGT search
** range (the module default, possibly overridden per query via the TVF
** params string). */
static int ngtSearch(NgtVtab *p, const std::vector<float> &query, sqlite3_int64 kTotal,
                     double epsilon, sqlite3_int64 edgeSize,
                     std::vector<NgtCursor::MatchResult> &out) {
  out.clear();
  if (kTotal <= 0) return SQLITE_OK;
  sqlite3_int64 live = (sqlite3_int64)p->index->getNumberOfObjects();
  if (live == 0 && p->delta.empty()) return SQLITE_OK;
  sqlite3_int64 total = live + (sqlite3_int64)p->delta.size();
  if (kTotal > total) kTotal = total;

  /* Graph search over the indexed objects.  Not-yet-indexed objects are
  ** not reachable through the graph, so their results come from the
  ** delta scan below. */
  std::vector<NgtCursor::MatchResult> graphResults;
  try {
    NGT::ObjectDistances objects;
    NGT::SearchQuery sc(query);
    sc.setResults(&objects);
    sc.setSize((size_t)kTotal);
    sc.setEpsilon(epsilon);
    /* -1 (unspecified / explicit "module default") leaves NGT's own
    ** default in place: edgeSize = -1 follows the index property
    ** (edgeSizeForSearch, 0 = unlimited).  0 forces unlimited, >0 caps
    ** the edges followed per node, -2 enables NGT's dynamic edge size
    ** (base + 10^(epsilon * rate), from the module args). */
    if (edgeSize != -1) sc.setEdgeSize((int)edgeSize);
    p->index->search(sc);
    graphResults.reserve(objects.size());
    for (const NGT::ObjectDistance &od : objects) {
      sqlite3_int64 rowid = ngtOidToRowid(p, od.id);
      if (rowid == 0) continue; /* removed mid-query; skip */
      graphResults.push_back({rowid, (double)od.distance});
    }
  } catch (NGT::Exception &err) {
    return ngtVtabError(p, "search failed", err.what());
  }

  /* Linear scan over the delta buffer (rows not yet in the repository). */
  std::vector<NgtCursor::MatchResult> deltaResults;
  if (!p->delta.empty()) {
    deltaResults.reserve(p->delta.size());
    for (const auto &d : p->delta) {
      double dist = ngtDeltaDistance(p, query, d.second);
      deltaResults.push_back({d.first, dist});
    }
  }

  out = std::move(graphResults);
  if (!deltaResults.empty()) {
    out.insert(out.end(), deltaResults.begin(), deltaResults.end());
    std::stable_sort(out.begin(), out.end(),
                     [](const NgtCursor::MatchResult &a, const NgtCursor::MatchResult &b) {
                       return a.distance < b.distance;
                     });
  }
  if (out.size() > (size_t)kTotal) out.resize((size_t)kTotal);
  return SQLITE_OK;
}

/* xBestIndex: recognize MATCH, k=?, LIMIT and OFFSET, plus the
** table-valued-function form (EQ on the hidden query column and on the
** hidden params column).  The plan string in idxStr records which argv
** slots xFilter receives, in this order:
**   'm' - MATCH value (the query vector)
**   'q' - EQ on the query column (TVF first argument: the query vector)
**   'p' - EQ on the params column (TVF second argument: '{K:10, ...}')
**   'k' - hidden k column value (explicit result count)
**   'l' - LIMIT value
**   'o' - OFFSET value
*/
int ngtBestIndex(sqlite3_vtab *pVtab, sqlite3_index_info *info) {
  NgtVtab *p = (NgtVtab *)pVtab;
  int iMatch = -1, iQuery = -1, iParams = -1, iK = -1, iLimit = -1, iOffset = -1;
  for (int i = 0; i < info->nConstraint; i++) {
    const sqlite3_index_info::sqlite3_index_constraint *c = &info->aConstraint[i];
    if (!c->usable) continue;
    if (c->op == SQLITE_INDEX_CONSTRAINT_MATCH &&
        (c->iColumn == NGT_COL_QUERY || c->iColumn == NGT_COL_VEC)) {
      iMatch = i;
    } else if (c->op == SQLITE_INDEX_CONSTRAINT_EQ && c->iColumn == NGT_COL_QUERY) {
      iQuery = i;
    } else if (c->op == SQLITE_INDEX_CONSTRAINT_EQ && c->iColumn == NGT_COL_PARAMS) {
      iParams = i;
    } else if (c->op == SQLITE_INDEX_CONSTRAINT_EQ && c->iColumn == NGT_COL_K) {
      iK = i;
    } else if (c->op == SQLITE_INDEX_CONSTRAINT_LIMIT) {
      iLimit = i;
    } else if (c->op == SQLITE_INDEX_CONSTRAINT_OFFSET) {
      iOffset = i;
    }
  }

  std::string plan;
  int argvIdx = 0;
  if (iMatch >= 0) {
    info->aConstraintUsage[iMatch].argvIndex = ++argvIdx;
    info->aConstraintUsage[iMatch].omit = 1;
    plan += NGT_PLAN_MATCH;
  } else if (iQuery >= 0) {
    /* TVF first argument.  If a MATCH constraint is present as well it
    ** wins; the EQ is omitted without taking a value. */
    info->aConstraintUsage[iQuery].argvIndex = ++argvIdx;
    info->aConstraintUsage[iQuery].omit = 1;
    plan += NGT_PLAN_QUERY;
  }
  if (iParams >= 0) {
    info->aConstraintUsage[iParams].argvIndex = ++argvIdx;
    info->aConstraintUsage[iParams].omit = 1;
    plan += NGT_PLAN_PARAMS;
  }
  if (iK >= 0) {
    info->aConstraintUsage[iK].argvIndex = ++argvIdx;
    info->aConstraintUsage[iK].omit = 1;
    plan += NGT_PLAN_K;
  }
  if (iLimit >= 0) {
    info->aConstraintUsage[iLimit].argvIndex = ++argvIdx;
    /* omit=0: SQLite still applies the LIMIT itself; we only read the
    ** value to size the NGT search. */
    plan += NGT_PLAN_LIMIT;
  }
  if (iOffset >= 0) {
    info->aConstraintUsage[iOffset].argvIndex = ++argvIdx;
    plan += NGT_PLAN_OFFSET;
  }

  if (!plan.empty()) {
    char *zPlan = sqlite3_mprintf("%s", plan.c_str());
    if (zPlan == 0) return SQLITE_NOMEM;
    info->idxStr = zPlan;
    info->needToFreeIdxStr = 1;
    info->idxNum = 1;
  } else {
    info->idxNum = 0;
  }

  /* MATCH results come out sorted by ascending distance. */
  if ((iMatch >= 0 || iQuery >= 0) && info->nOrderBy == 1 &&
      info->aOrderBy[0].iColumn == NGT_COL_DISTANCE && !info->aOrderBy[0].desc) {
    info->orderByConsumed = 1;
  }

  if (iMatch >= 0 || iQuery >= 0) {
    info->estimatedCost = 100.0;
    info->estimatedRows = NGT_DEFAULT_K;
  } else {
    size_t n = p->index ? p->index->getNumberOfObjects() : 0;
    info->estimatedCost = (double)(n ? n : 10) * 4.0;
    info->estimatedRows = n ? (sqlite3_int64)n : 10;
  }
  return SQLITE_OK;
}

int ngtOpen(sqlite3_vtab *pVtab, sqlite3_vtab_cursor **ppCursor) {
  (void)pVtab;
  NgtCursor *pCur = (NgtCursor *)sqlite3_malloc(sizeof(NgtCursor));
  if (pCur == 0) return SQLITE_NOMEM;
  new (pCur) NgtCursor();
  pCur->base.pVtab = pVtab;
  *ppCursor = &pCur->base;
  return SQLITE_OK;
}

int ngtClose(sqlite3_vtab_cursor *cur) {
  NgtCursor *pCur = (NgtCursor *)cur;
  if (pCur->stScan) sqlite3_finalize(pCur->stScan);
  pCur->~NgtCursor();
  sqlite3_free(pCur);
  return SQLITE_OK;
}

int ngtFilter(sqlite3_vtab_cursor *cur, int idxNum, const char *idxStr, int argc,
                     sqlite3_value **argv) {
  NgtVtab *p = (NgtVtab *)cur->pVtab;
  NgtCursor *pCur = (NgtCursor *)cur;
  int rc;

  /* Reset cursor state. */
  if (pCur->stScan) {
    sqlite3_finalize(pCur->stScan);
    pCur->stScan = 0;
  }
  pCur->results.clear();
  pCur->pos = 0;
  pCur->rowid = 0;
  pCur->eof = 1;

  /* Decode the plan. */
  int hasK = 0, hasLimit = 0, hasOffset = 0;
  sqlite3_value *pMatch = 0, *pParams = 0, *pK = 0, *pLimit = 0, *pOffset = 0;
  if (idxNum == 1 && idxStr) {
    int ai = 0;
    for (const char *pc = idxStr; *pc && ai < argc; pc++, ai++) {
      switch (*pc) {
        case NGT_PLAN_MATCH:  pMatch = argv[ai]; break;
        case NGT_PLAN_QUERY:  pMatch = argv[ai]; break;
        case NGT_PLAN_PARAMS: pParams = argv[ai]; break;
        case NGT_PLAN_K:      hasK = 1;      pK = argv[ai]; break;
        case NGT_PLAN_LIMIT:  hasLimit = 1;  pLimit = argv[ai]; break;
        case NGT_PLAN_OFFSET: hasOffset = 1; pOffset = argv[ai]; break;
      }
    }
  }

  if (pMatch == 0) {
    /* Full scan of the shadow table. */
    char *zSql = sqlite3_mprintf("SELECT id, vec FROM \"%w\".\"%w\" ORDER BY id", p->zDb, p->zShadow);
    if (zSql == 0) return SQLITE_NOMEM;
    rc = sqlite3_prepare_v2(p->db, zSql, -1, &pCur->stScan, 0);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) return ngtDbError(p, "cannot scan");
    pCur->mode = 0;
    rc = sqlite3_step(pCur->stScan);
    if (rc == SQLITE_ROW) {
      pCur->rowid = sqlite3_column_int64(pCur->stScan, 0);
      pCur->eof = 0;
      return SQLITE_OK;
    }
    if (rc == SQLITE_DONE) return SQLITE_OK;
    return ngtDbError(p, "cannot scan");
  }

  /* Options from the TVF second argument: FROM t(:vec, '{K: 10, epsilon: 0.1}') */
  double epsilon = p->epsilon;
  sqlite3_int64 kParam = 0;
  int hasKParam = 0;
  sqlite3_int64 edgeSize = -1;
  if (pParams != 0) {
    double eParam = 0;
    int hasEParam = 0;
    sqlite3_int64 edgeParam = 0;
    int hasEdgeParam = 0;
    char *zErr = ngtParseParams(pParams, &kParam, &hasKParam, &eParam, &hasEParam, &edgeParam,
                                &hasEdgeParam);
    if (zErr) {
      p->base.zErrMsg = zErr;
      return SQLITE_ERROR;
    }
    if (hasEParam) epsilon = eParam;
    if (hasEdgeParam) edgeSize = edgeParam;
  }

  /* MATCH query.  Result count: hidden k column beats K in the params
  ** string, which beats LIMIT; the default is NGT_DEFAULT_K. */
  sqlite3_int64 k = NGT_DEFAULT_K;
  if (hasK) {
    if (sqlite3_value_type(pK) == SQLITE_NULL || sqlite3_value_int64(pK) < 0) {
      return SQLITE_OK; /* Unusable k: no results */
    }
    k = sqlite3_value_int64(pK);
  } else if (hasKParam) {
    k = kParam;
  } else if (hasLimit) {
    if (sqlite3_value_type(pLimit) == SQLITE_NULL) {
      k = -1;
    } else {
      k = sqlite3_value_int64(pLimit);
      if (k < 0) k = -1; /* LIMIT -1: no limit */
    }
  }
  sqlite3_int64 offset = 0;
  if (hasOffset) {
    offset = sqlite3_value_int64(pOffset);
    if (offset < 0) offset = 0;
  }

  std::vector<float> query;
  char *zErr = ngtParseVector(p, pMatch, query);
  if (zErr) {
    p->base.zErrMsg = zErr;
    return SQLITE_ERROR;
  }

  rc = ngtEnsureFresh(p);
  if (rc != SQLITE_OK) return rc;
  rc = ngtEnsureSearchable(p);
  if (rc != SQLITE_OK) return rc;

  sqlite3_int64 kTotal =
      (k < 0) ? (sqlite3_int64)(p->index->getNumberOfObjects() + p->delta.size()) : k + offset;
  std::vector<NgtCursor::MatchResult> results;
  rc = ngtSearch(p, query, kTotal, epsilon, edgeSize, results);
  if (rc != SQLITE_OK) return rc;

  pCur->mode = 1;
  pCur->results = std::move(results);
  pCur->pos = 0;
  pCur->eof = pCur->results.empty();
  return SQLITE_OK;
}

int ngtNext(sqlite3_vtab_cursor *cur) {
  NgtCursor *pCur = (NgtCursor *)cur;
  if (pCur->mode == 0) {
    int rc = sqlite3_step(pCur->stScan);
    if (rc == SQLITE_ROW) {
      pCur->rowid = sqlite3_column_int64(pCur->stScan, 0);
      return SQLITE_OK;
    }
    if (rc == SQLITE_DONE) {
      pCur->eof = 1;
      return SQLITE_OK;
    }
    NgtVtab *pV = (NgtVtab *)cur->pVtab;
    return ngtDbError(pV, "cannot scan");
  }
  pCur->pos++;
  if (pCur->pos >= pCur->results.size()) pCur->eof = 1;
  return SQLITE_OK;
}

int ngtEof(sqlite3_vtab_cursor *cur) {
  return ((NgtCursor *)cur)->eof;
}

int ngtColumn(sqlite3_vtab_cursor *cur, sqlite3_context *ctx, int iCol) {
  NgtCursor *pCur = (NgtCursor *)cur;
  NgtVtab *p = (NgtVtab *)cur->pVtab;
  switch (iCol) {
    case NGT_COL_VEC: {
      if (pCur->mode == 0) {
        /* Full scan: the vector is column 1 of the scan statement. */
        const void *blob = sqlite3_column_blob(pCur->stScan, 1);
        int nByte = sqlite3_column_bytes(pCur->stScan, 1);
        if (nByte != p->dim * (int)sizeof(float) || blob == 0) {
          p->base.zErrMsg = sqlite3_mprintf("ngt: corrupt vector in shadow table");
          return SQLITE_CORRUPT_VTAB;
        }
        sqlite3_result_blob(ctx, blob, nByte, SQLITE_TRANSIENT);
      } else {
        /* MATCH: fetch from the shadow table by user rowid. */
        std::vector<float> vec;
        int rc = ngtReadVector(p, pCur->results[pCur->pos].rowid, vec);
        if (rc == SQLITE_NOTFOUND) {
          sqlite3_result_null(ctx);
          return SQLITE_OK;
        }
        if (rc != SQLITE_OK) return rc;
        sqlite3_result_blob(ctx, vec.data(), (int)(vec.size() * sizeof(float)), SQLITE_TRANSIENT);
      }
      return SQLITE_OK;
    }
    case NGT_COL_DISTANCE:
      if (pCur->mode == 1) {
        sqlite3_result_double(ctx, pCur->results[pCur->pos].distance);
      } else {
        sqlite3_result_null(ctx);
      }
      return SQLITE_OK;
    default:
      sqlite3_result_null(ctx);
      return SQLITE_OK;
  }
}

int ngtRowid(sqlite3_vtab_cursor *cur, sqlite3_int64 *pRowid) {
  NgtCursor *pCur = (NgtCursor *)cur;
  if (pCur->mode == 0) {
    *pRowid = pCur->rowid;
  } else {
    *pRowid = pCur->results[pCur->pos].rowid;
  }
  return SQLITE_OK;
}
