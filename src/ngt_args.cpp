/* ngt_args.cpp -- option parsing for both surfaces that take options:
** the module arguments of CREATE VIRTUAL TABLE (ngtParseArgs) and the
** table-valued-function params string '{K: 10, epsilon: 0.1}'
** (ngtParseParams). */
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

/* Parse the module arguments passed to CREATE VIRTUAL TABLE, following the
** same convention as FTS5: positional arguments name the vector column,
** `key=value` arguments are options.  Only one vector column is supported;
** it defaults to "vec" when no positional argument is given. */
int ngtParseArgs(NgtVtab *p, int argc, const char *const *argv, char **pzErr) {
  for (int i = 3; i < argc; i++) {
    /* Tolerate surrounding whitespace (e.g. "dim = 8"). */
    const char *ws = " \t\r\n";
    std::string arg(argv[i]);
    size_t s = arg.find_first_not_of(ws);
    size_t e = arg.find_last_not_of(ws);
    arg = (s == std::string::npos) ? std::string() : arg.substr(s, e - s + 1);
    std::string::size_type eq = arg.find('=');
    if (eq == std::string::npos) {
      /* Positional argument: the vector column name (FTS5-style). */
      if (p->zVecCol) {
        *pzErr = sqlite3_mprintf(
            "ngt: only one vector column can be declared (\"%s\" and \"%s\")",
            p->zVecCol, arg.c_str());
        return SQLITE_ERROR;
      }
      if (arg.empty() || !(isalpha((unsigned char)arg[0]) || arg[0] == '_')) {
        *pzErr = sqlite3_mprintf(
            "ngt: invalid vector column name \"%s\" (expected an identifier)", arg.c_str());
        return SQLITE_ERROR;
      }
      for (size_t j = 1; j < arg.size(); j++) {
        if (!(isalnum((unsigned char)arg[j]) || arg[j] == '_')) {
          *pzErr = sqlite3_mprintf(
              "ngt: invalid vector column name \"%s\" (expected an identifier)", arg.c_str());
          return SQLITE_ERROR;
        }
      }
      if (arg == "distance" || arg == "k" || arg == "rowid" || arg == "_rowid_" ||
          arg == "oid" || (p->zName && arg == p->zName)) {
        *pzErr = sqlite3_mprintf("ngt: vector column may not be named \"%s\"", arg.c_str());
        return SQLITE_ERROR;
      }
      p->zVecCol = sqlite3_mprintf("%s", arg.c_str());
      if (p->zVecCol == 0) return SQLITE_NOMEM;
      continue;
    }
    std::string key = arg.substr(0, eq);
    std::string val = arg.substr(eq + 1);
    /* Tolerate spaces around '=' (key "dim ", val " 8"). */
    s = key.find_first_not_of(ws);
    e = key.find_last_not_of(ws);
    key = (s == std::string::npos) ? std::string() : key.substr(s, e - s + 1);
    s = val.find_first_not_of(ws);
    e = val.find_last_not_of(ws);
    val = (s == std::string::npos) ? std::string() : val.substr(s, e - s + 1);
    /* Strip surrounding quotes from the value. */
    if (val.size() >= 2 && (val.front() == '\'' || val.front() == '"') && val.back() == val.front()) {
      val = val.substr(1, val.size() - 2);
    }
    if (key == "dim" || key == "dimension") {
      long v = strtol(val.c_str(), 0, 10);
      if (v < 1 || v > 4096) {
        *pzErr = sqlite3_mprintf("ngt: dim must be between 1 and 4096");
        return SQLITE_ERROR;
      }
      p->dim = (int)v;
    } else if (key == "distance") {
      char *zErr = ngtDistTypeFromName(val, &p->distType);
      if (zErr) {
        *pzErr = zErr;
        return SQLITE_ERROR;
      }
    } else if (key == "epsilon") {
      double v = strtod(val.c_str(), 0);
      if (!(v >= -1.0 && v <= 1.0)) {
        *pzErr = sqlite3_mprintf("ngt: epsilon must be between -1.0 and 1.0");
        return SQLITE_ERROR;
      }
      p->epsilon = v;
    } else if (key == "persist") {
      if (val == "1" || val == "on" || val == "true") {
        p->persist = true;
      } else if (val == "0" || val == "off" || val == "false") {
        p->persist = false;
      } else {
        *pzErr = sqlite3_mprintf("ngt: persist must be 0 or 1");
        return SQLITE_ERROR;
      }
    } else if (key == "graph") {
      /* Graph construction algorithm.  SNNG prunes edges while inserting
      ** (slower build, better search at high recall); the default remains
      ** NGT's ANNG.  OSNNG builds an SNNG and then runs the batch
      ** GraphOptimizer over it (the ONNG path, with an SNNG edge pool),
      ** so it implies optimize=1. */
      if (val == "snng") {
        p->graphType = NGT::NeighborhoodGraph::GraphTypeSNNG;
      } else if (val == "osnng") {
        p->graphType = NGT::NeighborhoodGraph::GraphTypeSNNG;
        p->osnng = true;
        p->optimize = true;
      } else {
        *pzErr = sqlite3_mprintf("ngt: graph must be snng or osnng (anng is the default)");
        return SQLITE_ERROR;
      }
    } else if (key == "edgesearch" || key == "edgebase" || key == "edgerate") {
      /* Search-side edge knobs.  edgesearch caps the edges followed per
      ** node (0 = unlimited, NGT's CLI default is 40); edgebase/edgerate
      ** parameterize dynamic edge size for queries passing edge_size=-2:
      ** edges = edgebase + 10^(epsilon * edgerate). */
      long long v = strtoll(val.c_str(), 0, 10);
      if (v < 0) {
        *pzErr = sqlite3_mprintf("ngt: %s must be a non-negative integer", key.c_str());
        return SQLITE_ERROR;
      }
      if (key == "edgesearch") {
        p->edgeSearch = (int)v;
      } else if (key == "edgebase") {
        p->edgeBase = (int)v;
      } else {
        p->edgeRate = (int)v;
      }
    } else if (key == "edges" || key == "minedges" || key == "maxedges") {
      /* Build-side graph knobs.  edges = candidates connected per inserted
      ** node (NGT's edgeSizeForCreation, 10 for ANNG / 100 for SNNG by
      ** default); minedges/maxedges bound the per-node degree (SNNG prunes
      ** into them).  Used by both ANNG and SNNG. */
      long long v = strtoll(val.c_str(), 0, 10);
      long long lo = (key == "minedges") ? 0 : 1;
      if (v < lo) {
        *pzErr = sqlite3_mprintf("ngt: %s must be an integer >= %lld", key.c_str(), lo);
        return SQLITE_ERROR;
      }
      if (key == "edges") {
        p->edges = (int)v;
      } else if (key == "minedges") {
        p->edgesMin = (int)v;
      } else {
        p->edgesMax = (int)v;
      }
    } else if (key == "multiplier" || key == "radius") {
      /* multiplier = searchMultiplier (insertion-search expansion, <= 1.0
      ** means off); radius = insertionRadiusCoefficient (default 1.0 --
      ** insertion-search epsilon 0; see ngt_defaults.h). */
      char *end = 0;
      double v = strtod(val.c_str(), &end);
      if (end == val.c_str() || *end != 0 || v < 0.0) {
        *pzErr = sqlite3_mprintf("ngt: %s must be a non-negative number", key.c_str());
        return SQLITE_ERROR;
      }
      if (key == "radius" && v <= 0.0) {
        *pzErr = sqlite3_mprintf("ngt: radius must be a positive number");
        return SQLITE_ERROR;
      }
      if (key == "multiplier") {
        p->multiplier = v;
      } else {
        p->radius = v;
      }
    } else if (key == "optimize") {
      /* ONNG optimization.  After each graph build the ANNG is saved and
      ** run through NGT's GraphOptimizer (batch: edge reconstruction +
      ** dynamic search coefficients + prefetch tuning), and the optimized
      ** index replaces the in-memory one.  Best effort: on failure the
      ** ANNG is kept. */
      if (val == "1" || val == "on" || val == "true") {
        p->optimize = true;
      } else if (val == "0" || val == "off" || val == "false") {
        p->optimize = false;
      } else {
        *pzErr = sqlite3_mprintf("ngt: optimize must be 0 or 1");
        return SQLITE_ERROR;
      }
    } else if (key == "rebuild") {
      long long v = strtoll(val.c_str(), 0, 10);
      if (v < 1) {
        *pzErr = sqlite3_mprintf("ngt: rebuild must be a positive integer");
        return SQLITE_ERROR;
      }
      p->rebuildThreshold = v;
    } else {
      *pzErr = sqlite3_mprintf("ngt: unknown argument \"%s\"", arg.c_str());
      return SQLITE_ERROR;
    }
  }
  if (p->dim <= 0) {
    *pzErr = sqlite3_mprintf("ngt: the dim=N argument is required (vector dimension)");
    return SQLITE_ERROR;
  }
  if (p->edgesMax >= 0 && p->edgesMin >= 0 && p->edgesMax < p->edgesMin) {
    *pzErr = sqlite3_mprintf("ngt: maxedges must be >= minedges");
    return SQLITE_ERROR;
  }
  if (p->osnng && !p->optimize) {
    /* graph='osnng' sets optimize=true itself, so reaching here means an
    ** explicit optimize=0 overrode it -- a contradiction. */
    *pzErr = sqlite3_mprintf("ngt: graph='osnng' implies optimize; drop optimize=0");
    return SQLITE_ERROR;
  }
  return SQLITE_OK;
}

/* Parse the optional second table-valued-function argument, a JSON-ish
** options string like '{K: 10, epsilon: 0.1}'.  Recognized keys (case
** insensitive): "k" - result count (>= 0), "epsilon" - NGT search range
** (-1.0..1.0), "edge_size" - max edges followed per node (-2 = dynamic
** base+10^(epsilon*rate), -1 = module default, 0 = unlimited, >0 = cap).
** Unknown keys or malformed values produce an error message; NULL or an
** empty string sets nothing. */
char *ngtParseParams(sqlite3_value *pVal, sqlite3_int64 *pK, int *pHasK, double *pEpsilon,
                            int *pHasEpsilon, sqlite3_int64 *pEdgeSize, int *pHasEdgeSize) {
  auto trim = [](std::string &t) {
    size_t b = t.find_first_not_of(" \t\r\n");
    size_t e = t.find_last_not_of(" \t\r\n");
    t = (b == std::string::npos) ? std::string() : t.substr(b, e - b + 1);
  };
  *pHasK = 0;
  *pHasEpsilon = 0;
  *pHasEdgeSize = 0;
  if (sqlite3_value_type(pVal) == SQLITE_NULL) return 0;
  if (sqlite3_value_type(pVal) != SQLITE_TEXT) {
    return sqlite3_mprintf(
        "ngt: the second table-valued-function argument must be a string like '{K: 10}'");
  }
  const unsigned char *z = sqlite3_value_text(pVal);
  if (z == 0) return 0;
  std::string s((const char *)z);
  trim(s);
  if (s.size() >= 2 && s.front() == '{' && s.back() == '}') s = s.substr(1, s.size() - 2);
  trim(s);
  if (s.empty()) return 0;
  size_t pos = 0;
  for (;;) {
    size_t comma = s.find(',', pos);
    std::string item =
        s.substr(pos, (comma == std::string::npos) ? std::string::npos : comma - pos);
    trim(item);
    if (!item.empty()) {
      size_t sep = item.find_first_of(":=");
      if (sep == std::string::npos) {
        return sqlite3_mprintf("ngt: malformed option \"%s\" (expected \"key: value\")",
                               item.c_str());
      }
      std::string key = item.substr(0, sep);
      std::string val = item.substr(sep + 1);
      trim(key);
      trim(val);
      for (char &ch : key) ch = (char)std::tolower((unsigned char)ch);
      if (key == "k") {
        char *end = 0;
        long long v = strtoll(val.c_str(), &end, 10);
        if (end == val.c_str() || *end != 0 || v < 0) {
          return sqlite3_mprintf("ngt: K must be a non-negative integer, got \"%s\"", val.c_str());
        }
        *pK = (sqlite3_int64)v;
        *pHasK = 1;
      } else if (key == "epsilon") {
        char *end = 0;
        double v = strtod(val.c_str(), &end);
        if (end == val.c_str() || *end != 0) {
          return sqlite3_mprintf("ngt: epsilon must be a number, got \"%s\"", val.c_str());
        }
        if (!(v >= -1.0 && v <= 1.0)) {
          return sqlite3_mprintf("ngt: epsilon must be between -1.0 and 1.0");
        }
        *pEpsilon = v;
        *pHasEpsilon = 1;
      } else if (key == "edge_size" || key == "edgesize") {
        char *end = 0;
        long long v = strtoll(val.c_str(), &end, 10);
        if (end == val.c_str() || *end != 0 || v < -2) {
          return sqlite3_mprintf(
              "ngt: edge_size must be an integer >= -2 (-2 dynamic, -1 default, "
              "0 unlimited, >0 cap), got \"%s\"",
              val.c_str());
        }
        *pEdgeSize = (sqlite3_int64)v;
        *pHasEdgeSize = 1;
      } else {
        return sqlite3_mprintf(
            "ngt: unknown option \"%s\" (expected K, epsilon or edge_size)", key.c_str());
      }
    }
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return 0;
}
