/* ngt_cache.cpp -- the persisted index cache: content hashing of the
** shadow table, the packed container format, save and restore of
** the NGT index, and the degenerate-optimizer-property guard. */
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
/* Index persistence (cache)                                              */
/* --------------------------------------------------------------------- */

/* After each graph build the serialized index is stored in the shadow
** table "<name>_index" (a single row: content hash + packed index files),
** so that a reopened connection can skip the rebuild.  The cache is pure
** optimization and is always validated against a hash of the shadow
** table: on any mismatch (rows inserted/updated/deleted since the save,
** direct edits to the shadow table, an older schema without the table)
** it is ignored and the normal lazy rebuild applies.  Every failure on
** the save side (read-only database, disk full, ...) is swallowed: the
** in-memory index works either way. */

#define NGT_IDX_MAGIC "NGTIDXC1"   /* 8-byte container signature */

/* Hash one shadow row (rowid + vector bytes).  FNV-1a over the bytes,
** accumulated into a wrapping sum, which makes the total independent of
** row order. */
uint64_t ngtHashRow(uint64_t acc, sqlite3_int64 id, const float *f, int dim) {
  uint64_t h = 1469598103934665603ULL;
  const unsigned char *b = (const unsigned char *)&id;
  for (size_t i = 0; i < sizeof(id); i++) {
    h ^= b[i];
    h *= 1099511628211ULL;
  }
  b = (const unsigned char *)f;
  for (int i = 0; i < dim * (int)sizeof(float); i++) {
    h ^= b[i];
    h *= 1099511628211ULL;
  }
  return acc + h; /* wrapping add */
}

/* Hash the whole shadow table. */
static int ngtHashShadow(NgtVtab *p, uint64_t *pHash) {
  char *zSql = sqlite3_mprintf("SELECT id, vec FROM \"%w\".\"%w\"", p->zDb, p->zShadow);
  if (zSql == 0) return SQLITE_NOMEM;
  sqlite3_stmt *st = 0;
  int rc = sqlite3_prepare_v2(p->db, zSql, -1, &st, 0);
  sqlite3_free(zSql);
  if (rc != SQLITE_OK) return SQLITE_ERROR;
  uint64_t hash = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const void *blob = sqlite3_column_blob(st, 1);
    int nByte = sqlite3_column_bytes(st, 1);
    if (nByte != p->dim * (int)sizeof(float) || blob == 0) {
      sqlite3_finalize(st);
      return SQLITE_CORRUPT_VTAB;
    }
    hash = ngtHashRow(hash, sqlite3_column_int64(st, 0), (const float *)blob, p->dim);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) return SQLITE_ERROR;
  *pHash = hash;
  return SQLITE_OK;
}

/* --- temporary directories -------------------------------------------- */

char *ngtMkTempDir(void) {
  const char *zTmp = getenv("TMPDIR");
  if (zTmp == 0 || *zTmp == 0) zTmp = "/tmp";
  char *zTpl = sqlite3_mprintf("%s/sqlite_ngt_XXXXXX", zTmp);
  if (zTpl == 0) return 0;
  if (mkdtemp(zTpl) == 0) {
    sqlite3_free(zTpl);
    return 0;
  }
  return zTpl;
}

void ngtRmDirRecursive(const char *zDir) {
  DIR *d = opendir(zDir);
  if (d == 0) return;
  std::string dir(zDir);
  struct dirent *e;
  while ((e = readdir(d)) != 0) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    std::string full = dir + "/" + e->d_name;
    struct stat st;
    if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      ngtRmDirRecursive(full.c_str());
    } else {
      unlink(full.c_str());
    }
  }
  closedir(d);
  rmdir(zDir);
}

/* --- container packing -------------------------------------------------
**
** Native byte order, fixed-width integers:
**   8B   magic "NGTIDXC1"
**   u32  flags (0)
**   u64  content hash of the shadow table at save time
**   u32  file count; per file: u32 nameLen, name bytes, u64 dataLen, data
**   u32  map size; per entry: i64 rowid, u64 object id
** The rowid/object-id map is needed because graph and tree nodes
** reference vectors by NGT object id, which is meaningless to a reloaded
** connection without it. */

static bool ngtReadWholeFile(const std::string &path, std::string &out) {
  std::ifstream f(path, std::ios::binary);
  if (!f.is_open()) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return f.good();
}

static void ngtPutU32(std::string &s, uint32_t v) { s.append((const char *)&v, 4); }
static void ngtPutU64(std::string &s, uint64_t v) { s.append((const char *)&v, 8); }

static bool ngtPackIndexFiles(const char *zDir, uint64_t hash,
                              const std::unordered_map<sqlite3_int64, NGT::ObjectID> &idToOid,
                              std::string &out) {
  out.assign(NGT_IDX_MAGIC, 8);
  ngtPutU32(out, 0);
  ngtPutU64(out, hash);
  DIR *d = opendir(zDir);
  if (d == 0) return false;
  std::vector<std::string> names;
  struct dirent *e;
  while ((e = readdir(d)) != 0) {
    if (e->d_name[0] == '.') continue;
    struct stat st;
    if (stat((std::string(zDir) + "/" + e->d_name).c_str(), &st) != 0 ||
        !S_ISREG(st.st_mode)) {
      continue;
    }
    names.push_back(e->d_name);
  }
  closedir(d);
  ngtPutU32(out, (uint32_t)names.size());
  for (const std::string &name : names) {
    std::string data;
    if (!ngtReadWholeFile(std::string(zDir) + "/" + name, data)) return false;
    ngtPutU32(out, (uint32_t)name.size());
    out.append(name);
    ngtPutU64(out, (uint64_t)data.size());
    out.append(data);
  }
  ngtPutU32(out, (uint32_t)idToOid.size());
  for (const auto &kv : idToOid) {
    sqlite3_int64 rowid = kv.first;
    uint64_t oid = (uint64_t)kv.second;
    out.append((const char *)&rowid, 8);
    out.append((const char *)&oid, 8);
  }
  return true;
}

/* One file entry extracted from the container (pointing into the blob). */
struct NgtIdxEntry {
  std::string name;
  const char *data;
  size_t len;
};

/* Parse the container (no side effects).  Returns false on any error. */
static bool ngtParseIndexContainer(const unsigned char *z, size_t n, uint64_t *pHash,
                                   std::vector<NgtIdxEntry> &files,
                                   std::vector<std::pair<sqlite3_int64, uint64_t>> &map) {
  size_t off = 0;
  auto need = [&](size_t bytes) -> bool { return bytes <= n - off; };
  auto getU32 = [&](uint32_t *v) -> bool {
    if (!need(4)) return false;
    memcpy(v, z + off, 4);
    off += 4;
    return true;
  };
  auto getU64 = [&](uint64_t *v) -> bool {
    if (!need(8)) return false;
    memcpy(v, z + off, 8);
    off += 8;
    return true;
  };
  if (!need(8) || memcmp(z, NGT_IDX_MAGIC, 8) != 0) return false;
  off = 8;
  uint32_t flags;
  if (!getU32(&flags) || flags != 0) return false;
  if (!getU64(pHash)) return false;
  uint32_t nFiles;
  if (!getU32(&nFiles)) return false;
  for (uint32_t i = 0; i < nFiles; i++) {
    uint32_t nameLen;
    if (!getU32(&nameLen) || !need(nameLen)) return false;
    NgtIdxEntry ent;
    ent.name.assign((const char *)z + off, nameLen);
    off += nameLen;
    if (ent.name.empty() || ent.name.find('/') != std::string::npos ||
        ent.name == "." || ent.name == "..") {
      return false;
    }
    uint64_t dataLen;
    if (!getU64(&dataLen) || !need(dataLen)) return false;
    ent.data = (const char *)z + off;
    ent.len = (size_t)dataLen;
    off += (size_t)dataLen;
    files.push_back(std::move(ent));
  }
  uint32_t nMap;
  if (!getU32(&nMap)) return false;
  map.reserve(nMap);
  for (uint32_t i = 0; i < nMap; i++) {
    sqlite3_int64 rowid;
    uint64_t oid;
    if (!need(16)) return false;
    memcpy(&rowid, z + off, 8);
    memcpy(&oid, z + off + 8, 8);
    off += 16;
    if (rowid == 0 || oid == 0) return false;
    map.push_back({rowid, oid});
  }
  return true;
}

/* Write extracted files into a fresh temp directory (returned via *pzDir,
** sqlite3_malloc'ed).  On failure the directory is removed. */
static bool ngtWriteIndexFiles(const std::vector<NgtIdxEntry> &files, char **pzDir) {
  char *zDir = ngtMkTempDir();
  if (zDir == 0) return false;
  for (const NgtIdxEntry &ent : files) {
    std::ofstream f(std::string(zDir) + "/" + ent.name, std::ios::binary);
    if (!f.is_open()) goto fail;
    f.write(ent.data, (std::streamsize)ent.len);
    f.close();
    if (!f.good()) goto fail;
  }
  *pzDir = zDir;
  return true;
fail:
  ngtRmDirRecursive(zDir);
  sqlite3_free(zDir);
  return false;
}

/* Persist the just-built graph into "<name>_index".  Called with the
** stderr mutex held (NGT's save may log), right after a build.  Best
** effort: errors are ignored.
**
** The cache is only written when the in-memory mirror (graph rows plus
** delta buffer) hashes to exactly the shadow table's content hash.  A
** mismatch means this connection's mirror is out of date -- e.g. rows
** inserted through another connection, or direct edits to the shadow
** table -- and storing the index would poison the cache for the next
** connection, so the save is skipped. */
void ngtSaveIndexCache(NgtVtab *p) {
  if (!p->persist || !p->hasIdxTable) return;
  if (p->index == 0 || p->index->getNumberOfObjects() == 0) return;
  /* Hash what the mirror actually contains. */
  uint64_t memHash = 0;
  try {
    for (const auto &kv : p->idToOid) {
      float *f = (float *)p->index->getObjectSpace().getObject((size_t)kv.second);
      memHash = ngtHashRow(memHash, kv.first, f, p->dim);
    }
  } catch (...) {
    return; /* Missing repository slot: do not save. */
  }
  for (const auto &d : p->delta) {
    memHash = ngtHashRow(memHash, d.first, d.second.data(), p->dim);
  }
  uint64_t hash = 0;
  if (ngtHashShadow(p, &hash) != SQLITE_OK) return;
  if (memHash != hash) return; /* Mirror diverged: never poison the cache. */
  char *zDir = ngtMkTempDir();
  if (zDir == 0) return;
  std::string packed;
  bool ok = false;
  try {
    p->index->save(zDir);
    ok = ngtPackIndexFiles(zDir, hash, p->idToOid, packed);
  } catch (...) {
    ok = false;
  }
  ngtRmDirRecursive(zDir);
  sqlite3_free(zDir);
  if (!ok) return;
  char *zSql = sqlite3_mprintf(
      "INSERT OR REPLACE INTO \"%w\".\"%w\"(id, hash, data) VALUES(1, ?, ?)",
      p->zDb, p->zIdxShadow);
  if (zSql == 0) return;
  sqlite3_stmt *st = 0;
  if (sqlite3_prepare_v2(p->db, zSql, -1, &st, 0) == SQLITE_OK) {
    /* The u64 hash round-trips through the signed SQLite integer. */
    sqlite3_bind_int64(st, 1, (sqlite3_int64)hash);
    sqlite3_bind_blob(st, 2, packed.data(), (int)packed.size(), SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  sqlite3_free(zSql);
}

/* Guard against a degenerate GraphOptimizer search-parameter tune-up.
**
** NGT's GraphOptimizer::adjustSearchCoefficients writes the tuned
** dynamic edge size (base/rate) into the optimized index's graph
** property verbatim -- but the in-process tuning path returns (0, 0)
** when it cannot measure (e.g. ground-truth creation over a handful of
** objects); the command-line path guards against that, the in-process
** one does not.  With edgeSizeForSearch = -2 (which the optimizer also
** sets unconditionally) the dynamic formula then evaluates to
** 0 + 10^((epsilon-1)*0) = 1: exactly one edge followed per node at
** every epsilon, so searches on small optimized tables return wrong
** nearest neighbours (wrong already at ~3 rows; a K of 3+ can still
** look right on a tiny graph by luck of the wider exploration radius).
** Detect that signature and restore sane coefficients -- the module's
** edgebase/edgerate (defaults 30/20), effectively unlimited on the
** small graphs where this fires.  Non-degenerate tuned values (e.g.
** 24/4 measured at 200k rows) are left untouched. */
void ngtFixDegenerateSearchProps(NgtVtab *p, NGT::Index *idx) {
  if (idx == 0) return;
  try {
    NGT::NeighborhoodGraph::Property &prop =
        static_cast<NGT::GraphIndex &>(idx->getIndex()).getGraphProperty();
    if (prop.edgeSizeForSearch == -2 && prop.dynamicEdgeSizeBase <= 0) {
      prop.dynamicEdgeSizeBase = p->edgeBase > 0 ? p->edgeBase : 30;
      if (prop.dynamicEdgeSizeRate <= 0) {
        prop.dynamicEdgeSizeRate = p->edgeRate > 0 ? p->edgeRate : 20;
      }
    }
  } catch (...) {
    /* Best effort: a degenerate property only costs accuracy. */
  }
}

/* Try to restore the graph from "<name>_index".  Called from ngtReload
** with the freshly computed content hash of the shadow table.  On any
** mismatch or failure this is a no-op and the lazy rebuild applies. */
void ngtTryLoadIndexCache(NgtVtab *p, uint64_t hash) {
  if (!p->persist || !p->hasIdxTable) return;
  char *zSql =
      sqlite3_mprintf("SELECT hash, data FROM \"%w\".\"%w\" WHERE id = 1", p->zDb, p->zIdxShadow);
  if (zSql == 0) return;
  sqlite3_stmt *st = 0;
  if (sqlite3_prepare_v2(p->db, zSql, -1, &st, 0) != SQLITE_OK) {
    sqlite3_free(zSql);
    return;
  }
  sqlite3_free(zSql);
  if (sqlite3_step(st) != SQLITE_ROW) {
    sqlite3_finalize(st);
    return;
  }
  uint64_t storedHash = (uint64_t)sqlite3_column_int64(st, 0);
  const unsigned char *blob = (const unsigned char *)sqlite3_column_blob(st, 1);
  int nByte = sqlite3_column_bytes(st, 1);
  if (blob == 0 || storedHash != hash) {
    sqlite3_finalize(st);
    return; /* Stale or foreign cache: rebuild the normal way. */
  }
  /* The column memory is freed by finalize; take a copy first. */
  std::vector<unsigned char> packed(blob, blob + nByte);
  sqlite3_finalize(st);

  std::vector<NgtIdxEntry> files;
  std::vector<std::pair<sqlite3_int64, uint64_t>> map;
  uint64_t savedHash = 0;
  if (!ngtParseIndexContainer(packed.data(), packed.size(), &savedHash, files, map)) return;
  char *zDir = 0;
  if (!ngtWriteIndexFiles(files, &zDir)) return;

  auto idx = std::make_unique<NGT::Index>();
  bool opened = false;
  {
    std::lock_guard<std::mutex> lock(ngtStderrMutex);
    NgtQuiet quiet;
    try {
      idx->open(zDir);
      opened = true;
    } catch (...) {
      opened = false;
    }
  }
  ngtRmDirRecursive(zDir);
  sqlite3_free(zDir);
  if (!opened) return;
  /* Older caches (and any cache written before the guard below) may hold
  ** the degenerate optimizer property; patch it in memory on every load. */
  ngtFixDegenerateSearchProps(p, idx.get());

  p->idToOid.clear();
  p->oidToId.clear();
  for (const auto &kv : map) {
    p->idToOid[kv.first] = (NGT::ObjectID)kv.second;
    p->oidToId[(NGT::ObjectID)kv.second] = kv.first;
  }
  p->index = std::move(idx);
  p->delta.clear();
  p->indexed = true;
}
