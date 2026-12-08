/*
** sqlite3_ngt.cpp -- SQLite loadable extension that embeds NGT,
** a neighborhood-graph vector index, as a virtual table.
**
** Usage:
**
**   .load ./ngt
**   CREATE VIRTUAL TABLE items USING ngt(dim=3, distance='l2');
**     -- or name the vector column explicitly (FTS5-style):
**   CREATE VIRTUAL TABLE items USING ngt(embedding, dim=3, distance='l2');
**   INSERT INTO items(vec) VALUES('[0.1, 0.2, 0.3]');   -- JSON text
**   INSERT INTO items(vec) VALUES(x'...' );             -- or float32 blob
**   SELECT rowid, distance FROM items
**    WHERE items MATCH '[0.1, 0.2, 0.3]' ORDER BY distance LIMIT 10;
**
** Scalar helpers (no index involved):
**   SELECT ngt_distance('[3,4]', '[0,0]');           -- exact distance, default l2
**   SELECT ngt_distance(a, b, 'cosine');             -- any module metric name
**   SELECT ngt_normalize('[3,4]');                   -- -> [0.6,0.8]
**   SELECT ngt_to_text(ngt_to_blob('[1,2]'));        -- format conversion
**   SELECT ngt_dim('[1,2,3]');
**
** Design:
**
**   * Each virtual table instance owns one shadow table
**     "<name>_data(id INTEGER PRIMARY KEY, vec BLOB)" where `id` is the
**     user-visible rowid (explicit or auto-assigned) and `vec` holds the
**     original vector as `dim` native-endian float32 values.  The shadow
**     table is the single source of truth.
**
**   * An in-memory NGT index (NGT::Index, float vectors) mirrors the
**     shadow table.  Rows are buffered in a "delta" list first and only
**     moved into the NGT object repository when the graph is (re)built,
**     so rows deleted before their first build never reach NGT at all.
**     Rows already in the graph are deleted with NGT's remove(); since
**     NGT 2.9.2 the detached repository slot is skipped by createIndex()
**     and its id is recycled by a later insert.  DELETE and UPDATE
**     therefore take effect immediately.  A bidirectional map translates
**     between NGT object ids (graph rows only) and user rowids.
**
**   * The graph is built lazily on the first MATCH -- the delta buffer is
**     flushed into the object repository and createIndex() is run -- and
**     rebuilt incrementally (NGT's createIndex() only indexes objects that
**     are not yet in the graph) when the number of buffered rows since the
**     last build reaches `rebuild`.
**
**   * Rows in the delta buffer (recently inserted, or re-inserted by
**     UPDATE) are still returned: MATCH computes exact distances for delta
**     vectors in software, merges them with the graph-search results and
**     sorts by distance.  Results are therefore always complete and correct
**     with respect to the shadow table; only ranking accuracy of the graph
**     part is approximate (standard NGT behaviour, tunable via epsilon).
**
**   * MATCH, the hidden `k` column, LIMIT and OFFSET are all recognized
**     by xBestIndex.  `k` (e.g. `WHERE v MATCH ? AND k = 20`) or the
**     LIMIT value selects the search size; OFFSET is added to the search
**     size so that LIMIT/OFFSET windows are correct.  With no LIMIT and
**     no `k`, the default search size is 10.
**
**   * Table-valued-function form (vec1-compatible): FROM t(:vec, :params)
**     passes the query vector as the first argument and an optional
**     JSON-ish options string '{K: 10, epsilon: 0.1, edge_size: 0}' as
**     the second.  K beats LIMIT; the hidden `k` column beats K.
**     `edge_size` caps the graph edges followed per node (0 = unlimited,
**     -1 = the module `edgesearch` default, -2 = NGT dynamic edge size
**     base + 10^(epsilon*rate)): lower is faster with lower recall.
**
**   * The built graph is persisted into the shadow table "<name>_index"
**     after each build (validated by a hash of "<name>_data"), so a
**     reopened connection skips the rebuild.  Best effort: failures are
**     ignored and the module arg `persist = 0` turns it off.
**
**   * `graph = 'snng'` builds a seed-node neighbourhood graph (edge
**     pruning at insert time) instead of the default ANNG: slower to
**     build, faster and more accurate at high recall.
**
**   * Build-side graph parameters (module args, apply to ANNG and SNNG):
**     `edges` = neighbours connected per inserted node (NGT's
**     edgeSizeForCreation; defaults 10 for ANNG, 100 for SNNG's CLI
**     recipe), `minedges`/`maxedges` = per-node degree bounds used by
**     SNNG's pruning, `multiplier` = insertion-search expansion factor
**     (searchMultiplier, <= 1.0 off), `radius` = insertion exploration
**     coefficient (insertionRadiusCoefficient, default 1.0 -- insertion
**     search epsilon 0; pass 1.1 for NGT's original behaviour).
**
**   * `optimize = 1` turns the built ANNG into an ONNG after every
**     build: the graph is saved and run through NGT's GraphOptimizer
**     (batch edge reconstruction + dynamic search coefficients), and
**     the optimized index replaces the in-memory one.  Best effort --
**     on failure the ANNG stays.  Costs a batch optimization after
**     every rebuild, so favour read-heavy tables or a high `rebuild`
**     threshold.
**
**   * `graph = 'osnng'` is the same pipeline with an SNNG base: build
**     the SNNG (its recipe args apply), then optimize.  The optimizer
**     re-picks ~10 out / ~120 in edges from the input graph's pool, so
**     the SNNG's pruned, more symmetric edge pool is what differs from
**     the ONNG (ANNG pool) output.  Implies optimize=1 (combine with
**     `edges = N` to bound the SNNG build cost, e.g. 30).
**
**     Note: NGT's optimizer tunes the dynamic search edge size over
**     sample queries and can degenerate on very small tables (writing
**     a coefficient pair that collapses to one edge per node).  The
**     extension detects that signature after optimizing (and after
**     restoring an index cache) and restores sane coefficients, so
**     small optimize=1/osnng tables answer exactly like optimize=0.
**
** Build:
**
**   g++ -O2 -fPIC -shared -fopenmp \
**       -I ngt/lib -I ngt/build/lib -I <sqlite3 headers> \
**       all source files in src/ ngt/build/lib/NGT/libngt.a \
**       -lgomp -lpthread -lm -lopenblas -o ngt.so
*/
#include "sqlite3ext.h"
SQLITE_EXTENSION_INIT1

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

#ifndef SQLITE_NGT_VERSION
#define SQLITE_NGT_VERSION "0.1.0"
#endif

static int ngtInitCommon(sqlite3 *db, void *pAux, int argc, const char *const *argv,
                         sqlite3_vtab **ppVtab, char **pzErr, int isCreate) {
  (void)pAux;
  int rc;
  /* The struct has non-trivial C++ members, so construct it in place on
  ** top of sqlite3_malloc'ed memory (freed via sqlite3_free in
  ** ngtDisconnectInternal after an explicit destructor call). */
  NgtVtab *p = (NgtVtab *)sqlite3_malloc(sizeof(NgtVtab));
  if (p == 0) return SQLITE_NOMEM;
  new (p) NgtVtab();
  p->db = db;
  p->zDb = sqlite3_mprintf("%s", argv[1]);
  p->zName = sqlite3_mprintf("%s", argv[2]);
  p->zShadow = sqlite3_mprintf("%s_data", argv[2]);
  p->zIdxShadow = sqlite3_mprintf("%s_index", argv[2]);
  if (p->zDb == 0 || p->zName == 0 || p->zShadow == 0 || p->zIdxShadow == 0) {
    rc = SQLITE_NOMEM;
    goto error;
  }
  rc = ngtParseArgs(p, argc, argv, pzErr);
  if (rc != SQLITE_OK) goto error;
  if (p->zVecCol == 0) {
    p->zVecCol = sqlite3_mprintf("vec");
    if (p->zVecCol == 0) {
      rc = SQLITE_NOMEM;
      goto error;
    }
  }

  /* The column named like the table (first, hidden) makes "WHERE <table>
  ** MATCH ?" work and receives the first TVF argument; the second hidden
  ** column receives the second TVF argument '{K:10, epsilon:0.1}'.
  ** (The same convention vec1 uses for its TVF form.) */
  {
    char *zDecl = sqlite3_mprintf(
        "CREATE TABLE x(\"%w\" HIDDEN, params TEXT HIDDEN, %w BLOB, distance DOUBLE, k INTEGER HIDDEN)",
        p->zName, p->zVecCol);
    if (zDecl == 0) {
      rc = SQLITE_NOMEM;
      goto error;
    }
    rc = sqlite3_declare_vtab(db, zDecl);
    sqlite3_free(zDecl);
  }
  if (rc != SQLITE_OK) {
    *pzErr = sqlite3_mprintf("ngt: %s", sqlite3_errmsg(db));
    goto error;
  }

  if (isCreate) {
    char *zSql = sqlite3_mprintf(
        "CREATE TABLE \"%w\".\"%w\"(id INTEGER PRIMARY KEY, vec BLOB NOT NULL)", p->zDb, p->zShadow);
    rc = sqlite3_exec(db, zSql, 0, 0, pzErr);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) goto error;
  } else {
    /* The shadow table must already exist. */
    char *zSql = sqlite3_mprintf("SELECT 1 FROM \"%w\".\"%w\" LIMIT 1", p->zDb, p->zShadow);
    sqlite3_stmt *st = 0;
    rc = sqlite3_prepare_v2(db, zSql, -1, &st, 0);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) {
      *pzErr = sqlite3_mprintf("ngt: shadow table \"%s\" is missing", p->zShadow);
      goto error;
    }
    sqlite3_finalize(st);
  }

  /* Index cache table: created together with the vtab.  Tables from older
  ** versions may not have one, in which case persistence is quietly
  ** disabled for them. */
  if (isCreate) {
    char *zSql = sqlite3_mprintf(
        "CREATE TABLE \"%w\".\"%w\"(id INTEGER PRIMARY KEY, hash INTEGER, data BLOB)",
        p->zDb, p->zIdxShadow);
    rc = sqlite3_exec(db, zSql, 0, 0, pzErr);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) goto error;
    p->hasIdxTable = true;
  } else {
    char *zSql = sqlite3_mprintf(
        "SELECT 1 FROM \"%w\".sqlite_master WHERE type='table' AND name=%Q",
        p->zDb, p->zIdxShadow);
    sqlite3_stmt *st = 0;
    if (zSql != 0 && sqlite3_prepare_v2(db, zSql, -1, &st, 0) == SQLITE_OK) {
      p->hasIdxTable = (sqlite3_step(st) == SQLITE_ROW);
    }
    if (st) sqlite3_finalize(st);
    sqlite3_free(zSql);
  }

  rc = ngtReload(p);
  if (rc != SQLITE_OK) {
    /* zErrMsg already set on p->base; transfer it out. */
    if (p->base.zErrMsg) {
      *pzErr = p->base.zErrMsg;
      p->base.zErrMsg = 0;
    }
    goto error;
  }

  *ppVtab = &p->base;
  return SQLITE_OK;

error:
  rc = rc ? rc : SQLITE_ERROR;
  if (p->stGetVec) sqlite3_finalize(p->stGetVec);
  if (p->stDataVersion) sqlite3_finalize(p->stDataVersion);
  sqlite3_free(p->zDb);
  sqlite3_free(p->zName);
  sqlite3_free(p->zShadow);
  sqlite3_free(p->zIdxShadow);
  sqlite3_free(p->zVecCol);
  sqlite3_free(p->base.zErrMsg);
  p->~NgtVtab();
  sqlite3_free(p);
  return rc;
}

static int ngtCreate(sqlite3 *db, void *pAux, int argc, const char *const *argv,
                     sqlite3_vtab **ppVtab, char **pzErr) {
  return ngtInitCommon(db, pAux, argc, argv, ppVtab, pzErr, 1);
}

static int ngtConnect(sqlite3 *db, void *pAux, int argc, const char *const *argv,
                      sqlite3_vtab **ppVtab, char **pzErr) {
  return ngtInitCommon(db, pAux, argc, argv, ppVtab, pzErr, 0);
}

static int ngtDisconnectInternal(NgtVtab *p, int dropShadow) {
  int rc = SQLITE_OK;
  if (p->stGetVec) {
    sqlite3_finalize(p->stGetVec);
    p->stGetVec = 0;
  }
  if (p->stDataVersion) {
    sqlite3_finalize(p->stDataVersion);
    p->stDataVersion = 0;
  }
  if (dropShadow) {
    char *zSql = sqlite3_mprintf("DROP TABLE \"%w\".\"%w\"", p->zDb, p->zShadow);
    rc = sqlite3_exec(p->db, zSql, 0, 0, &p->base.zErrMsg);
    sqlite3_free(zSql);
    if (rc == SQLITE_OK && p->hasIdxTable) {
      zSql = sqlite3_mprintf("DROP TABLE \"%w\".\"%w\"", p->zDb, p->zIdxShadow);
      rc = sqlite3_exec(p->db, zSql, 0, 0, &p->base.zErrMsg);
      sqlite3_free(zSql);
    }
  }
  sqlite3_free(p->zDb);
  sqlite3_free(p->zName);
  sqlite3_free(p->zShadow);
  sqlite3_free(p->zIdxShadow);
  sqlite3_free(p->zVecCol);
  sqlite3_free(p->base.zErrMsg);
  p->~NgtVtab();
  sqlite3_free(p);
  return rc;
}

static int ngtDisconnect(sqlite3_vtab *pVtab) {
  return ngtDisconnectInternal((NgtVtab *)pVtab, 0);
}

static int ngtDestroy(sqlite3_vtab *pVtab) {
  return ngtDisconnectInternal((NgtVtab *)pVtab, 1);
}

static int ngtShadowName(const char *zName) {
  size_t n = strlen(zName);
  return (n >= 5 && strcmp(zName + n - 5, "_data") == 0) ||
         (n >= 6 && strcmp(zName + n - 6, "_index") == 0);
}

static sqlite3_module ngtModule = {
    3,              /* iVersion */
    ngtCreate,      /* xCreate */
    ngtConnect,     /* xConnect */
    ngtBestIndex,   /* xBestIndex */
    ngtDisconnect,  /* xDisconnect */
    ngtDestroy,     /* xDestroy */
    ngtOpen,        /* xOpen */
    ngtClose,       /* xClose */
    ngtFilter,      /* xFilter */
    ngtNext,        /* xNext */
    ngtEof,         /* xEof */
    ngtColumn,      /* xColumn */
    ngtRowid,       /* xRowid */
    ngtUpdate,      /* xUpdate */
    ngtBegin,       /* xBegin */
    ngtSync,        /* xSync */
    ngtCommit,      /* xCommit */
    ngtRollback,    /* xRollback */
    0,              /* xFindFunction */
    ngtRename,      /* xRename */
    ngtSavepoint,   /* xSavepoint */
    ngtRelease,     /* xRelease */
    ngtRollbackTo,  /* xRollbackTo */
    ngtShadowName,  /* xShadowName */
#if SQLITE_VERSION_NUMBER >= 3044000
    0               /* xIntegrity (declared from SQLite 3.44; never called
                     * while iVersion is 3) */
#endif
};

/* --------------------------------------------------------------------- */
/* Scalar functions                                                       */
/* --------------------------------------------------------------------- */

/* All vector scalar functions take the same input formats as the virtual
** table (JSON-array text, float32 blobs, bare numbers for 1-d vectors).
** NULL input produces a NULL result. */

/* Parse a vector argument for a scalar function.  On NULL or invalid input
** the result is set and non-zero is returned. */
static int ngtScalarVectorArg(sqlite3_context *ctx, sqlite3_value *pVal, std::vector<float> &out) {
  if (sqlite3_value_type(pVal) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return 1;
  }
  char *zErr = ngtParseVectorAny(pVal, out);
  if (zErr) {
    sqlite3_result_error(ctx, zErr, -1);
    sqlite3_free(zErr);
    return 1;
  }
  return 0;
}

static void ngtResultBlob(sqlite3_context *ctx, const std::vector<float> &v) {
  sqlite3_result_blob(ctx, v.data(), (int)(v.size() * sizeof(float)), SQLITE_TRANSIENT);
}

static void ngtResultVectorText(sqlite3_context *ctx, const std::vector<float> &v) {
  std::string s;
  ngtSerializeVector(v, s);
  sqlite3_result_text(ctx, s.data(), (int)s.size(), SQLITE_TRANSIENT);
}

/* ngt_dim(V): the number of components of a vector value. */
static void ngtDimFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  std::vector<float> v;
  if (ngtScalarVectorArg(ctx, argv[0], v)) return;
  sqlite3_result_int(ctx, (int)v.size());
}

/* ngt_to_blob(V): the vector as a float32 blob. */
static void ngtToBlobFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  if (sqlite3_value_type(argv[0]) == SQLITE_BLOB) {
    /* Already a blob: pass it through, but only if it could be float32
    ** values at all (the same rule ngt_to_text applies on the way back). */
    int nByte = sqlite3_value_bytes(argv[0]);
    if (nByte % (int)sizeof(float) != 0) {
      sqlite3_result_error(
          ctx, "ngt: vector blob must be a multiple of 4 bytes (float32 values)", -1);
      return;
    }
    const float *f = (const float *)sqlite3_value_blob(argv[0]);
    for (int i = 0; i < nByte / (int)sizeof(float); i++) {
      if (!std::isfinite(f[i])) {
        sqlite3_result_error(ctx, "ngt: vector components must be finite numbers", -1);
        return;
      }
    }
    sqlite3_result_value(ctx, argv[0]);
    return;
  }
  std::vector<float> v;
  if (ngtScalarVectorArg(ctx, argv[0], v)) return;
  ngtResultBlob(ctx, v);
}

/* ngt_to_text(V): the vector as JSON-array text ("[1,2,3]"). */
static void ngtToTextFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  std::vector<float> v;
  if (ngtScalarVectorArg(ctx, argv[0], v)) return;
  ngtResultVectorText(ctx, v);
}

/* ngt_normalize(V): the L2-normalized vector, in the input's format
** (blob -> blob, text -> text, number -> number). */
static void ngtNormalizeFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  int vt = sqlite3_value_type(argv[0]);
  std::vector<float> v;
  if (ngtScalarVectorArg(ctx, argv[0], v)) return;
  double n2 = 0.0;
  for (float f : v) n2 += (double)f * (double)f;
  if (n2 <= 0.0) {
    sqlite3_result_error(ctx, "ngt: cannot normalize an empty or zero vector", -1);
    return;
  }
  double norm = std::sqrt(n2);
  for (float &f : v) f = (float)((double)f / norm);
  if (vt == SQLITE_BLOB) {
    ngtResultBlob(ctx, v);
  } else if (vt == SQLITE_INTEGER || vt == SQLITE_FLOAT) {
    sqlite3_result_double(ctx, v[0]);
  } else {
    ngtResultVectorText(ctx, v);
  }
}

/* ngt_distance(V1, V2 [, METRIC]): the exact distance between two vectors,
** outside any index.  METRIC defaults to 'l2' and uses the same names as
** the module's distance= option. */
static void ngtDistanceFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  std::vector<float> a, b;
  if (ngtScalarVectorArg(ctx, argv[0], a)) return;
  if (ngtScalarVectorArg(ctx, argv[1], b)) return;
  if (a.empty()) {
    sqlite3_result_error(ctx, "ngt: empty vector", -1);
    return;
  }
  if (a.size() != b.size()) {
    char *zErr = sqlite3_mprintf("ngt: vectors must have the same number of components (%d vs %d)",
                                 (int)a.size(), (int)b.size());
    sqlite3_result_error(ctx, zErr, -1);
    sqlite3_free(zErr);
    return;
  }
  NGT::ObjectSpace::DistanceType distType = NGT::ObjectSpace::DistanceType::DistanceTypeL2;
  if (argc == 3 && sqlite3_value_type(argv[2]) != SQLITE_NULL) {
    if (sqlite3_value_type(argv[2]) != SQLITE_TEXT) {
      sqlite3_result_error(ctx, "ngt: the distance name must be text", -1);
      return;
    }
    const char *zMetric = (const char *)sqlite3_value_text(argv[2]);
    char *zErr = ngtDistTypeFromName(zMetric ? zMetric : "", &distType);
    if (zErr) {
      sqlite3_result_error(ctx, zErr, -1);
      sqlite3_free(zErr);
      return;
    }
  }
  /* The angular/cosine family divides by the vector norms; NGT has no
  ** meaningful answer there either, so refuse explicitly instead of
  ** returning NULL for a NaN. */
  switch (distType) {
    case NGT::ObjectSpace::DistanceType::DistanceTypeAngle:
    case NGT::ObjectSpace::DistanceType::DistanceTypeCosine:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedAngle:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedCosine:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedL2: {
      double n2a = 0.0, n2b = 0.0;
      for (float f : a) n2a += (double)f * (double)f;
      for (float f : b) n2b += (double)f * (double)f;
      if (n2a <= 0.0 || n2b <= 0.0) {
        sqlite3_result_error(ctx, "ngt: the angle/cosine distances are undefined for zero vectors",
                             -1);
        return;
      }
      break;
    }
    default:
      break;
  }
  sqlite3_result_double(ctx, ngtMetricDistance(distType, a, b));
}

static void ngtVersionFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argv;
  (void)argc;
  sqlite3_result_text(ctx,
                      sqlite3_mprintf("sqlite-ngt %s (NGT %s)", SQLITE_NGT_VERSION,
                                      NGT::Version::getVersion().c_str()),
                      -1, SQLITE_TRANSIENT);
}

#ifdef _WIN32
__declspec(dllexport)
#endif
/* Extension entry point.  With the library named "ngt.so", SQLite finds
** this via the default naming convention (sqlite3_<name>_init). */
extern "C" int sqlite3_ngt_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi) {
  int rc = SQLITE_OK;
  SQLITE_EXTENSION_INIT2(pApi);
  (void)pzErrMsg;
  rc = sqlite3_create_function(db, "ngt_version", 0, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtVersionFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_distance", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtDistanceFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_distance", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtDistanceFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_normalize", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtNormalizeFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_to_blob", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtToBlobFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_to_text", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0,
                               ngtToTextFunc, 0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_function(db, "ngt_dim", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, 0, ngtDimFunc,
                               0, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_create_module(db, "ngt", &ngtModule, 0);
  return rc;
}
