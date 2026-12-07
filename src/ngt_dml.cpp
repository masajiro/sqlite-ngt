/* ngt_dml.cpp -- writes and table plumbing: shadow-table access,
** xUpdate (INSERT/DELETE/UPDATE with the delta buffer), transaction
** and savepoint callbacks, and xRename. */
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

/* --------------------------------------------------------------------- */
/* Shadow table access                                                    */
/* --------------------------------------------------------------------- */

/* Read the stored vector for a user rowid.  Returns an SQLite result
** code; on SQLITE_OK the vector is copied into `out`. */
int ngtReadVector(NgtVtab *p, sqlite3_int64 id, std::vector<float> &out) {
  if (p->stGetVec == 0) {
    char *zSql = sqlite3_mprintf("SELECT vec FROM \"%w\".\"%w\" WHERE id=?", p->zDb, p->zShadow);
    int rc = sqlite3_prepare_v2(p->db, zSql, -1, &p->stGetVec, 0);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) return ngtDbError(p, "cannot read vector"), rc;
  }
  if (sqlite3_reset(p->stGetVec) != SQLITE_OK) return ngtDbError(p, "cannot read vector");
  if (sqlite3_bind_int64(p->stGetVec, 1, id) != SQLITE_OK) return ngtDbError(p, "cannot read vector");
  int rc = sqlite3_step(p->stGetVec);
  if (rc == SQLITE_ROW) {
    const void *blob = sqlite3_column_blob(p->stGetVec, 0);
    int nByte = sqlite3_column_bytes(p->stGetVec, 0);
    if (nByte == p->dim * (int)sizeof(float) && blob) {
      const float *f = (const float *)blob;
      out.assign(f, f + p->dim);
      rc = SQLITE_OK;
    } else {
      rc = SQLITE_CORRUPT_VTAB;
    }
  } else if (rc == SQLITE_DONE) {
    rc = SQLITE_NOTFOUND;
  } else {
    rc = ngtDbError(p, "cannot read vector");
  }
  sqlite3_reset(p->stGetVec);
  return rc;
}

/* Run one shadow-table statement:
**   zSqlFmt    - SQL with two %w specifiers (db name, shadow name)
**   nBind      - 1: bind id only; 2: bind id + value2 (int64); 3: bind id + blob
**   value2     - second int64 binding (nBind==2)
**   pVec       - vector blob binding (nBind==3)
** Statements must not return rows. */
static int ngtRunShadow(NgtVtab *p, const char *zSqlFmt, int nBind, sqlite3_int64 id,
                        sqlite3_int64 value2, const std::vector<float> *pVec) {
  char *zSql = sqlite3_mprintf(zSqlFmt, p->zDb, p->zShadow);
  if (zSql == 0) return SQLITE_NOMEM;
  sqlite3_stmt *st = 0;
  int rc = sqlite3_prepare_v2(p->db, zSql, -1, &st, 0);
  sqlite3_free(zSql);
  if (rc != SQLITE_OK) return ngtDbError(p, "shadow update failed");
  do {
    if (sqlite3_bind_int64(st, 1, id) != SQLITE_OK) { rc = SQLITE_ERROR; break; }
    if (nBind >= 2) {
      if (nBind == 2) {
        if (sqlite3_bind_int64(st, 2, value2) != SQLITE_OK) { rc = SQLITE_ERROR; break; }
      } else if (pVec) {
        const float *f = pVec->data();
        if (sqlite3_bind_blob(st, 2, f, (int)(pVec->size() * sizeof(float)),
                              SQLITE_STATIC) != SQLITE_OK) {
          rc = SQLITE_ERROR;
          break;
        }
      }
    }
    rc = sqlite3_step(st);
    if (rc == SQLITE_DONE) {
      rc = SQLITE_OK;
    } else if (rc == SQLITE_ROW) {
      rc = SQLITE_ERROR;
    } else {
      rc = ngtDbError(p, "shadow update failed");
    }
  } while (0);
  sqlite3_finalize(st);
  return rc;
}

/* Whether a rowid is buffered in the delta list (not yet in the repository). */
static bool ngtDeltaHas(NgtVtab *p, sqlite3_int64 rowid) {
  for (const auto &d : p->delta) {
    if (d.first == rowid) return true;
  }
  return false;
}

/* Drop a rowid from the delta list. */
static void ngtDeltaErase(NgtVtab *p, sqlite3_int64 rowid) {
  for (auto it = p->delta.begin(); it != p->delta.end(); ++it) {
    if (it->first == rowid) {
      p->delta.erase(it);
      return;
    }
  }
}

/* xUpdate: handle INSERT, DELETE and UPDATE.  See the "VUpdate" opcode
** documentation: argv[0] is the old rowid (NULL for INSERT), argv[1] is
** the new rowid (NULL to auto-assign, only meaningful for INSERT), and
** argv[2..] are the column values (absent for DELETE, argc==1).
**
** Writes reach the shadow table first (the source of truth); on failure
** the in-memory state is flagged stale and reloaded before the next use.
** Otherwise DELETE/UPDATE mutate the in-memory state right away: graph
** rows are removed with NGT's remove() and buffered ("delta") rows are
** dropped or replaced in the buffer, so the change is visible to the
** very next MATCH without any reload. */
int ngtUpdate(sqlite3_vtab *pVtab, int argc, sqlite3_value **argv, sqlite3_int64 *pRowid) {
  NgtVtab *p = (NgtVtab *)pVtab;
  int rc;

  rc = ngtEnsureFresh(p);
  if (rc != SQLITE_OK) return rc;

  if (argc == 1) {
    /* DELETE: argv[0] = rowid */
    sqlite3_int64 rowid = sqlite3_value_int64(argv[0]);
    auto oidIt = p->idToOid.find(rowid);
    if (oidIt == p->idToOid.end() && !ngtDeltaHas(p, rowid)) {
      p->base.zErrMsg = sqlite3_mprintf("ngt: no such rowid: %lld", (long long)rowid);
      return SQLITE_NOTFOUND;
    }
    rc = ngtRunShadow(p, "DELETE FROM \"%w\".\"%w\" WHERE id=?", 1, rowid, 0, 0);
    if (rc != SQLITE_OK) {
      p->stale = true;
      return rc;
    }
    if (oidIt != p->idToOid.end()) {
      /* Graph row: remove it from the index.  With NGT 2.9.2+ the
      ** detached repository slot is skipped by the next createIndex()
      ** and its id is recycled by a later insert. */
      {
        std::lock_guard<std::mutex> lock(ngtStderrMutex);
        NgtQuiet quiet;
        try {
          p->index->remove((NGT::ObjectID)oidIt->second);
        } catch (NGT::Exception &err) {
          p->stale = true;
          return ngtVtabError(p, "cannot remove vector", err.what());
        }
      }
      p->oidToId.erase(oidIt->second);
      p->idToOid.erase(oidIt);
    } else {
      /* Buffered row: not in the repository yet, so dropping the buffer
      ** entry is all there is to it. */
      ngtDeltaErase(p, rowid);
    }
    return SQLITE_OK;
  }

  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    /* INSERT: argv[1] = rowid (NULL to auto-assign), argv[4] = vec
    ** (argv[2]/argv[3] are the hidden query/params columns, argv[5] the
    ** distance and argv[6] the k column - not writable, ignored). */
    std::vector<float> vec;
    char *zErr = ngtParseVector(p, argv[4], vec);
    if (zErr) {
      p->base.zErrMsg = zErr;
      return SQLITE_ERROR;
    }
    sqlite3_int64 rowid;
    int hasRid = sqlite3_value_type(argv[1]) != SQLITE_NULL;
    if (hasRid) {
      rowid = sqlite3_value_int64(argv[1]);
      if (p->idToOid.find(rowid) != p->idToOid.end() || ngtDeltaHas(p, rowid)) {
        p->base.zErrMsg = sqlite3_mprintf("ngt: rowid %lld already exists", (long long)rowid);
        return SQLITE_CONSTRAINT;
      }
    } else {
      rowid = p->nextId;
    }
    rc = ngtRunShadow(p, "INSERT INTO \"%w\".\"%w\"(id, vec) VALUES(?,?)", 3, rowid, 0, &vec);
    if (rc != SQLITE_OK) {
      p->stale = true;
      return rc;
    }
    /* Buffer the row; it joins the object repository at the next build. */
    p->delta.push_back({rowid, std::move(vec)});
    if (rowid >= p->nextId) p->nextId = rowid + 1;
    *pRowid = rowid;
    return SQLITE_OK;
  }

  /* UPDATE: argv[0] = old rowid, argv[1] = new rowid, argv[4] = vec */
  sqlite3_int64 oldRowid = sqlite3_value_int64(argv[0]);
  std::vector<float> vec;
  char *zErr = ngtParseVector(p, argv[4], vec);
  if (zErr) {
    p->base.zErrMsg = zErr;
    return SQLITE_ERROR;
  }
  int hasNewRid = sqlite3_value_type(argv[1]) != SQLITE_NULL;
  sqlite3_int64 newRowid = hasNewRid ? sqlite3_value_int64(argv[1]) : oldRowid;

  auto oidIt = p->idToOid.find(oldRowid);
  bool graphRow = oidIt != p->idToOid.end();
  if (!graphRow && !ngtDeltaHas(p, oldRowid)) {
    p->base.zErrMsg = sqlite3_mprintf("ngt: no such rowid: %lld", (long long)oldRowid);
    return SQLITE_NOTFOUND;
  }
  if (newRowid != oldRowid &&
      (p->idToOid.find(newRowid) != p->idToOid.end() || ngtDeltaHas(p, newRowid))) {
    p->base.zErrMsg = sqlite3_mprintf("ngt: rowid %lld already exists", (long long)newRowid);
    return SQLITE_CONSTRAINT;
  }

  /* Rowid change moves the shadow row after the vector update (which
  ** still targets the old rowid). */
  rc = ngtRunShadow(p, "UPDATE \"%w\".\"%w\" SET vec=?2 WHERE id=?1", 3, oldRowid, 0, &vec);
  if (rc == SQLITE_OK && newRowid != oldRowid) {
    rc = ngtRunShadow(p, "UPDATE \"%w\".\"%w\" SET id=?2 WHERE id=?1", 2, oldRowid, newRowid, 0);
  }
  if (rc != SQLITE_OK) {
    p->stale = true;
    return rc;
  }

  if (graphRow) {
    /* Drop the old vector from the graph; the replacement is buffered
    ** below and joins the graph at the next build. */
    {
      std::lock_guard<std::mutex> lock(ngtStderrMutex);
      NgtQuiet quiet;
      try {
        p->index->remove((NGT::ObjectID)oidIt->second);
      } catch (NGT::Exception &err) {
        p->stale = true;
        return ngtVtabError(p, "cannot remove vector", err.what());
      }
    }
    p->oidToId.erase(oidIt->second);
    p->idToOid.erase(oidIt);
  } else {
    ngtDeltaErase(p, oldRowid);
  }
  p->delta.push_back({newRowid, std::move(vec)});
  if (newRowid >= p->nextId) p->nextId = newRowid + 1;
  *pRowid = newRowid;
  return SQLITE_OK;
}

/* Savepoint / transaction support.
**
** The in-memory NGT index mirrors the shadow table, which SQLite itself
** rolls back as an ordinary table.  A rollback can therefore leave the
** in-memory state either ahead of (rolled-back INSERT) or behind
** (rolled-back DELETE/UPDATE) the restored shadow table.  Setting the
** stale flag invalidates the mirror; the next use reloads it from the
** (already restored) shadow table.
**
** xBegin must be implemented (even as a no-op): SQLite only adds a
** virtual table to its transaction array - and only then calls
** xSavepoint/xRelease/xRollbackTo/xRollback on it - when the module
** provides xBegin. */
int ngtBegin(sqlite3_vtab *pVtab) {
  (void)pVtab;
  return SQLITE_OK;
}

int ngtSync(sqlite3_vtab *pVtab) {
  (void)pVtab;
  return SQLITE_OK;
}

int ngtCommit(sqlite3_vtab *pVtab) {
  (void)pVtab;
  return SQLITE_OK;
}

int ngtRollback(sqlite3_vtab *pVtab) {
  ((NgtVtab *)pVtab)->stale = true;
  return SQLITE_OK;
}

int ngtSavepoint(sqlite3_vtab *pVtab, int n) {
  (void)pVtab;
  (void)n;
  return SQLITE_OK;
}

int ngtRelease(sqlite3_vtab *pVtab, int n) {
  (void)pVtab;
  (void)n;
  return SQLITE_OK;
}

int ngtRollbackTo(sqlite3_vtab *pVtab, int n) {
  (void)n;
  ((NgtVtab *)pVtab)->stale = true;
  return SQLITE_OK;
}

int ngtRename(sqlite3_vtab *pVtab, const char *zNew) {
  NgtVtab *p = (NgtVtab *)pVtab;
  char *zNewShadow = sqlite3_mprintf("%s_data", zNew);
  char *zSql = sqlite3_mprintf("ALTER TABLE \"%w\".\"%w\" RENAME TO \"%w\"", p->zDb, p->zShadow, zNewShadow);
  int rc = sqlite3_exec(p->db, zSql, 0, 0, &p->base.zErrMsg);
  sqlite3_free(zSql);
  if (rc != SQLITE_OK) {
    sqlite3_free(zNewShadow);
    return rc;
  }
  sqlite3_free(p->zName);
  sqlite3_free(p->zShadow);
  p->zName = sqlite3_mprintf("%s", zNew);
  p->zShadow = zNewShadow;
  if (p->hasIdxTable) {
    char *zNewIdx = sqlite3_mprintf("%s_index", zNew);
    zSql = sqlite3_mprintf("ALTER TABLE \"%w\".\"%w\" RENAME TO \"%w\"", p->zDb, p->zIdxShadow, zNewIdx);
    rc = sqlite3_exec(p->db, zSql, 0, 0, &p->base.zErrMsg);
    sqlite3_free(zSql);
    if (rc != SQLITE_OK) {
      sqlite3_free(zNewIdx);
      return rc;
    }
    sqlite3_free(p->zIdxShadow);
    p->zIdxShadow = zNewIdx;
  }
  return p->zName ? SQLITE_OK : SQLITE_NOMEM;
}
