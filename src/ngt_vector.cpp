/* ngt_vector.cpp -- vector codec and small shared helpers: parsing
** vectors from SQL values, serializing them back, the distance
** metrics shared by the search path and the scalar SQL functions,
** and the vtab error helpers. */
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

/* Defined here, declared in ngt_internal.h (see the stderr-quiet note
** there for why every NGT-calling file shares it). */
std::mutex ngtStderrMutex;

/* --------------------------------------------------------------------- */
/* Small helpers                                                          */
/* --------------------------------------------------------------------- */

/* Parse a vector of any length from an sqlite3_value into `out`.
**
** Accepted inputs:
**   * BLOB: n*4 bytes of float32 values (native endianness)
**   * TEXT: JSON-style array "[1,2,3]" or bare "1 2 3" / "1,2,3"
**   * INTEGER/FLOAT: a bare number (a 1-dimensional vector)
**
** Returns an error message (sqlite3_mprintf'ed, caller frees) or NULL. */
char *ngtParseVectorAny(sqlite3_value *pVal, std::vector<float> &out) {
  int vt = sqlite3_value_type(pVal);
  out.clear();
  if (vt == SQLITE_BLOB) {
    int nByte = sqlite3_value_bytes(pVal);
    if (nByte % (int)sizeof(float) != 0) {
      return sqlite3_mprintf(
          "ngt: vector blob must be a multiple of 4 bytes (float32 values), got %d bytes", nByte);
    }
    const float *f = (const float *)sqlite3_value_blob(pVal);
    out.assign(f, f + nByte / (int)sizeof(float));
  } else if (vt == SQLITE_TEXT) {
    const unsigned char *zText = sqlite3_value_text(pVal);
    if (zText == 0) return sqlite3_mprintf("ngt: out of memory");
    const char *z = (const char *)zText;
    const char *zEnd = z + strlen(z);
    const char *pc = z;
    while (pc < zEnd) {
      while (pc < zEnd && (*pc == ' ' || *pc == '\t' || *pc == '\n' || *pc == '\r' ||
                           *pc == ',' || *pc == '[' || *pc == ']')) {
        pc++;
      }
      if (pc >= zEnd) break;
      char *pNext = 0;
      double v = strtod(pc, &pNext);
      if (pNext == pc) {
        return sqlite3_mprintf("ngt: cannot parse vector text near \"%s\"", pc);
      }
      out.push_back((float)v);
      pc = pNext;
    }
  } else if (vt == SQLITE_INTEGER || vt == SQLITE_FLOAT) {
    out.push_back((float)sqlite3_value_double(pVal));
  } else {
    return sqlite3_mprintf("ngt: vector must be a blob of float32 values or text");
  }
  for (float f : out) {
    if (!std::isfinite(f)) {
      return sqlite3_mprintf("ngt: vector components must be finite numbers");
    }
  }
  return 0;
}

/* ngtParseVectorAny plus the table's dimensionality check (kept here so
** every vtab input produces the same messages as before the scalar
** functions were added). */
char *ngtParseVector(NgtVtab *p, sqlite3_value *pVal, std::vector<float> &out) {
  int vt = sqlite3_value_type(pVal);
  if (vt == SQLITE_BLOB) {
    int nByte = sqlite3_value_bytes(pVal);
    if (nByte != p->dim * (int)sizeof(float)) {
      return sqlite3_mprintf("ngt: vector blob must be exactly %d bytes (%d float32 values), got %d",
                             p->dim * (int)sizeof(float), p->dim, nByte);
    }
  } else if (vt == SQLITE_INTEGER || vt == SQLITE_FLOAT) {
    if (p->dim != 1) {
      return sqlite3_mprintf("ngt: a scalar value can only be used for dim=1 tables");
    }
  }
  char *zErr = ngtParseVectorAny(pVal, out);
  if (zErr) return zErr;
  if ((int)out.size() != p->dim) {
    return sqlite3_mprintf("ngt: vector must have exactly %d components, got %d", p->dim,
                           (int)out.size());
  }
  return 0;
}

/* Serialize a vector as JSON-array text ("[1,2,3]").  Each component uses
** the shortest decimal representation that reads back as the same float32
** value (a fixed %.9g would also round-trip, but prints 0.1f as
** 0.100000001). */
void ngtSerializeVector(const std::vector<float> &v, std::string &out) {
  char buf[32];
  out = "[";
  for (size_t i = 0; i < v.size(); i++) {
    for (int prec = 1; prec <= 9; prec++) {
      snprintf(buf, sizeof(buf), "%.*g", prec, (double)v[i]);
      if (prec == 9 || strtof(buf, 0) == v[i]) break;
    }
    if (i) out += ",";
    out += buf;
  }
  out += "]";
}

/* Map a distance metric name to NGT's enum (the same names the module's
** distance= option and ngt_distance() accept).  Returns an error message
** (sqlite3_mprintf'ed, caller frees) or NULL. */
char *ngtDistTypeFromName(const std::string &val, NGT::ObjectSpace::DistanceType *out) {
  if (val == "l2") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeL2;
  } else if (val == "l1") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeL1;
  } else if (val == "angle") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeAngle;
  } else if (val == "cosine") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeCosine;
  } else if (val == "normalized-angle") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedAngle;
  } else if (val == "normalized-cosine") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedCosine;
  } else if (val == "normalized-l2") {
    *out = NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedL2;
  } else {
    return sqlite3_mprintf(
        "ngt: unknown distance \"%s\" (expected l2, l1, angle, cosine, normalized-angle, "
        "normalized-cosine or normalized-l2)",
        val.c_str());
  }
  return 0;
}

/* Distance between two equal-length vectors under one of the metrics the
** module accepts.  Matches what NGT computes for indexed objects: the
** angular/cosine family is scale-invariant, which covers the Normalized*
** types without normalizing explicitly (for NormalizedL2 the normalized
** L2 distance is sqrt(2 - 2*cos)). */
double ngtMetricDistance(NGT::ObjectSpace::DistanceType distType,
                                const std::vector<float> &q, const std::vector<float> &v) {
  const size_t n = q.size();
  switch (distType) {
    case NGT::ObjectSpace::DistanceType::DistanceTypeL1: {
      double d = 0.0;
      for (size_t i = 0; i < n; i++) d += std::fabs((double)q[i] - (double)v[i]);
      return d;
    }
    case NGT::ObjectSpace::DistanceType::DistanceTypeL2: {
      double d = 0.0;
      for (size_t i = 0; i < n; i++) {
        double diff = (double)q[i] - (double)v[i];
        d += diff * diff;
      }
      return std::sqrt(d);
    }
    case NGT::ObjectSpace::DistanceType::DistanceTypeAngle:
    case NGT::ObjectSpace::DistanceType::DistanceTypeCosine:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedAngle:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedCosine:
    case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedL2: {
      double dot = 0.0, nq = 0.0, nv = 0.0;
      for (size_t i = 0; i < n; i++) {
        dot += (double)q[i] * (double)v[i];
        nq += (double)q[i] * (double)q[i];
        nv += (double)v[i] * (double)v[i];
      }
      double cos = dot / std::sqrt(nq * nv);
      switch (distType) {
        case NGT::ObjectSpace::DistanceType::DistanceTypeAngle:
        case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedAngle:
          if (cos >= 1.0) return 0.0;
          if (cos <= -1.0) return std::acos(-1.0);
          return std::acos(cos);
        case NGT::ObjectSpace::DistanceType::DistanceTypeNormalizedL2: {
          double d = 2.0 - 2.0 * cos;
          return d < 0.0 ? 0.0 : std::sqrt(d);
        }
        default: {
          /* Cosine / NormalizedCosine: |1 - cos| */
          double d = 1.0 - cos;
          return d < 0.0 ? -d : d;
        }
      }
    }
    default: {
      /* Should not happen; fall back to L2. */
      double d = 0.0;
      for (size_t i = 0; i < n; i++) {
        double diff = (double)q[i] - (double)v[i];
        d += diff * diff;
      }
      return std::sqrt(d);
    }
  }
}

/* Distance between a query and a (not yet indexed) delta vector, computed
** so that it matches exactly what NGT computes for indexed objects,
** including the normalization NGT applies on insert/query for the
** Normalized* distance types. */
double ngtDeltaDistance(NgtVtab *p, const std::vector<float> &q, const std::vector<float> &v) {
  return ngtMetricDistance(p->distType, q, v);
}

/* Report an error on the virtual table. */
int ngtVtabError(NgtVtab *p, const char *zWhat, const std::string &msg) {
  p->base.zErrMsg = sqlite3_mprintf("ngt: %s: %s", zWhat, msg.c_str());
  return SQLITE_ERROR;
}

/* Report the pending connection error on the virtual table. */
int ngtDbError(NgtVtab *p, const char *zWhat) {
  p->base.zErrMsg = sqlite3_mprintf("ngt: %s: %s", zWhat, sqlite3_errmsg(p->db));
  return SQLITE_ERROR;
}
