# sqlite-ngt: embed NGT vector search into SQLite as a loadable extension
#
# Targets:
#   make          - build ngt.so (the SQLite extension)
#   make libngt   - build the NGT static library (done automatically)
#   make sqlite3  - build the sqlite3 shell used for testing
#   make cli      - build the standalone sqlite-ngt CLI (shell + extension
#                   statically registered; a release asset, see below)
#   make test     - run the test suite
#   make wheel    - build the Python wheel into python/dist/
#   make npm-pack - stage the binary and pack the npm tarball into js/
#   make clean

CXX      ?= g++
CC       ?= gcc
CXXFLAGS ?= -O2 -fPIC -fopenmp -Wall -Wno-unused-parameter
CFLAGS   ?= -O2

NGT_DIR       := ngt
NGT_LIB       := $(NGT_DIR)/build/lib/NGT/libngt.a
SQLITE_DIR    := sqlite
SQLITE_AMALG  := $(SQLITE_DIR)/sqlite-amalgamation-3540100
SQLITE3       := ./sqlite3
SOURCES       := $(wildcard src/*.cpp)
HEADERS       := $(wildcard src/*.h)

SQLITE_VERSION := 3540100
SQLITE_URL     := https://sqlite.org/2026/sqlite-amalgamation-$(SQLITE_VERSION).zip

NGT_CXXFLAGS := -I$(NGT_DIR)/lib -I$(NGT_DIR)/build/lib -I$(SQLITE_AMALG)

# The CLI registration shim links only into the standalone CLI (make cli).
# The loadable ngt.so must NOT carry it: the shim includes sqlite3.h
# directly, which would reintroduce the undefined sqlite3_* symbols the
# loadable build must not have (see the amalgamation comment below and
# src/ngt_cli_init.cpp).
EXT_SOURCES   := $(filter-out src/ngt_cli_init.cpp,$(SOURCES))

# Extra cmake args for the NGT build (see the macOS build step in CI:
# brew's keg-only libomp needs explicit find_package(OpenMP) hints).
NGT_CMAKE_EXTRA ?=

# x86_64 only: the extension TU must share NGT's MemoryCache family.
# NGT's static library is built by its own cmake pinned to the AVX2 ISA
# (-march=haswell via NGT_AVX2=ON below), so it allocates via the X86
# MemoryCache (PrimitiveComparatorX86.h: 0xAB/0xCD marker + walk-back
# free).  An extension TU compiled without -mavx2 falls into the NoArch
# MemoryCache (plain new[]/delete[]), and with NGT_FLAT_OBJECT_REPOSITORY=ON
# Index::insert (a template instantiated in this TU) then frees an
# X86-aligned pointer through plain delete[] -- glibc reads the 0xCD fill
# as a chunk header and SEGVs in arena_for_chunk.  -mavx2 puts the
# extension TU in the same family (-mavx alone is not enough: the
# defines.h cascade needs __AVX2__).  No effect on aarch64 / macOS arm64
# (NEON is unconditional there; both TUs already match).  Requires an
# AVX2-capable (Haswell 2013+) CPU.  The ISA is pinned on both sides
# instead of NGT's default -march=native, which bakes whatever the build
# machine supports (up to AVX-512 on newer runners) into the shipped
# binaries and would SIGILL on older CPUs.  Override with NGT_EXT_ARCH=
# and/or NGT_CMAKE_EXTRA= if ever needed.  See docs/decisions.md
# (#15, #27).
ifeq ($(shell uname -m),x86_64)
NGT_EXT_ARCH ?= -mavx2
# Pin NGT itself to AVX2: its cmake then uses -O3 -ffast-math
# -march=haswell -DNDEBUG instead of the default -O3 -ffast-math
# -march=native (verified: the generated flags.make contains haswell and
# no native; NGT_MARCH_NATIVE_DISABLED=ON alone would also drop -O3 /
# -ffast-math, so it is not used).
NGT_CMAKE_EXTRA += -DNGT_AVX2=ON
endif

# aarch64: pin NGT to the universal ARMv8-A baseline the same way.  NGT's
# default -march=native bakes the build runner's optional extensions (SVE
# on newer CI runners) into the shipped binaries, which SIGILLs on the
# much larger population of non-SVE aarch64 CPUs (Graviton2, Ampere
# Altra, ...; release 0.1.0 shipped such a wheel and crashed there).
# NGT_AVX_DISABLED=ON selects NGT's own ARM64 branch, which drops the
# march flag entirely (-O3 -ffast-math -DNDEBUG): GCC then targets plain
# ARMv8-A and still auto-vectorizes to its mandatory NEON/ASIMD.  On ARM
# the flag gates only x86 AVX code paths (__AVX2__ is never defined
# there), so NGT's behavior is unchanged.  See docs/decisions.md (#30).
ifeq ($(shell uname -m),aarch64)
NGT_CMAKE_EXTRA += -DNGT_AVX_DISABLED=ON
endif

.PHONY: all libngt sqlite3 cli test wheel npm-pack clean

all: ngt.so

# --- NGT static library -------------------------------------------------
libngt:
	@if [ ! -d $(NGT_DIR) ]; then \
	  git clone --depth 1 https://github.com/NGT-labs/NGT.git $(NGT_DIR); \
	  if [ -f ngt-local.patch ]; then \
	    git -C $(NGT_DIR) apply ../ngt-local.patch \
	      || echo "warning: ngt-local.patch did not apply (upstream may have changed)"; \
	  fi; \
	fi
	mkdir -p $(NGT_DIR)/build

# NGT_FLAT_OBJECT_REPOSITORY=ON (restored to the ngt-local.patch default):
# the 2026-12-04 x86_64 SEGV was never the flat repository itself but a
# per-TU MemoryCache mismatch -- NGT's static library (built then with its
# default -march=native; pinned to -march=haswell via NGT_AVX2=ON since
# #27) allocates with the X86 marker MemoryCache while an extension TU
# built without -mavx2 frees via the NoArch plain delete[].  NGT_EXT_ARCH
# above aligns the extension TU to the same family, which removes the
# crash with NGT left completely untouched (verified on an x86_64 VM:
# minimal repro green, 200-vector smoke green incl. reopen).  See
# docs/decisions.md (#15) for the full diagnosis.
	cd $(NGT_DIR)/build && cmake .. -DBUILD_SHARED_LIBS=OFF \
	  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
	  -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF -DNGT_QBG_DISABLED=ON \
	  -DNGT_FLAT_OBJECT_REPOSITORY=ON \
	  $(NGT_CMAKE_EXTRA)
	$(MAKE) -C $(NGT_DIR)/build -j2

$(NGT_LIB): libngt

# --- sqlite3 amalgamation (downloaded, not in git) -----------------------
# Provides sqlite3ext.h for the extension and shell.c/sqlite3.c for the
# test shell.  ngt.so MUST be compiled against this amalgamation: when it
# is absent the build silently falls back to whatever sqlite3ext.h the
# system provides (e.g. the macOS SDK), and then the extension links real
# sqlite3_* symbols instead of routing calls through the sqlite3_api
# table.  At dlopen those bind to whichever SQLite is loaded first -- on
# macOS the system libsqlite3, not the SQLite inside the host process
# (apsw bundles its own) -- so a second SQLite instance ends up operating
# on the host's db handle and SEGVs (the macOS wheel smoke crash; the
# Linux wheel smoke only ever passed because the direct symbols happened
# to resolve to the host's own SQLite).  With this amalgamation the
# extension carries no undefined sqlite3 symbols and works against any
# host SQLite.
$(SQLITE_AMALG):
	@if [ ! -d $(SQLITE_AMALG) ]; then \
	  mkdir -p $(SQLITE_DIR); \
	  curl -fsSL --connect-timeout 15 --max-time 180 --retry 5 --retry-delay 3 \
	    -o $(SQLITE_DIR)/amalgamation.zip $(SQLITE_URL); \
	  python3 -c "import zipfile; zipfile.ZipFile('$(SQLITE_DIR)/amalgamation.zip').extractall('$(SQLITE_DIR)')"; \
	fi

# --- sqlite3 shell (for testing) -----------------------------------------
sqlite3: $(SQLITE_AMALG)
	$(CC) $(CFLAGS) -o $(SQLITE3) $(SQLITE_AMALG)/shell.c $(SQLITE_AMALG)/sqlite3.c \
	  -I$(SQLITE_AMALG) \
	  -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE \
	  -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_ENABLE_LOAD_EXTENSION=1 \
	  -DSQLITE_ENABLE_COLUMN_METADATA -ldl -lm -lpthread

# --- the extension ------------------------------------------------------
# NGT is built with NGT_QBG_DISABLED=ON (the QBG/quantized components are
# unused by the extension) so nothing references BLAS: no OpenBLAS
# dependency, and none of its threading/NUMA code (which livelocks and
# segfaults on some x86_64 VMs).  Only the OpenMP runtime is linked.
#
# LIBS is overridable for platforms where OpenMP lives outside the default
# link path (macOS: LIBS="-lomp -L$(brew --prefix libomp)/lib -lpthread -lm"
# with CXXFLAGS="-O2 -fPIC -std=gnu++17 -Xpreprocessor -fopenmp -I$(brew
# --prefix libomp)/include ...").
# LDFLAGS: macOS needs "-undefined dynamic_lookup" — the SQLite API
# symbols are supplied by the host process at dlopen time, and ld there
# rejects undefined symbols by default (Linux -shared allows them).
LIBS ?= -lgomp -lpthread -lm
LDFLAGS ?=

ngt.so: $(EXT_SOURCES) $(HEADERS) $(NGT_LIB) $(SQLITE_AMALG)
	$(CXX) $(CXXFLAGS) $(NGT_EXT_ARCH) -shared $(LDFLAGS) $(NGT_CXXFLAGS) -o $@ $(EXT_SOURCES) $(NGT_LIB) \
	  $(LIBS)

# --- standalone CLI (release asset) --------------------------------------
# A standard sqlite3 shell with the extension statically registered: no
# .load, no OpenMP runtime on the target machine, and no requirement that
# the host SQLite can load extensions.  Three parts:
#
#   1. every extension TU is compiled with -DSQLITE_CORE, which makes the
#      SQLITE_EXTENSION_INIT* macros no-ops and binds the sqlite3_*
#      calls directly (sqlite3ext.h switches itself off under CORE);
#   2. the amalgamation is compiled with
#      -DSQLITE_EXTRA_INIT=sqlite3_ngt_static_init, the hook that
#      registers the entry point via sqlite3_auto_extension() exactly
#      once during sqlite3_initialize (src/ngt_cli_init.cpp);
#   3. the OpenMP runtime is linked statically (CLI_LIBS), so the one
#      binary's only dynamic dependency is glibc (Linux) / the OS
#      libraries (macOS).
#
# The shell keeps SQLITE_ENABLE_LOAD_EXTENSION: the CLI still loads
# other extensions normally.  The ISA pinning (NGT_EXT_ARCH /
# NGT_CMAKE_EXTRA above) applies unchanged, so the CLI binary has the
# same CPU requirements as the wheel: x86_64 needs AVX2, aarch64
# targets plain ARMv8-A.
#
# CLI_LDFLAGS / CLI_LIBS are overridable per platform.  The Linux
# defaults resolve libgomp.a from the compiler's own directory
# (g++ -print-file-name) and pin libstdc++/libgcc statically.  macOS has
# no static libc++ (the system libc++ IS part of the OS, so that
# dependency is fine) and brew's libomp is keg-only, so CI overrides:
#   make cli CXX=clang++ \
#     CXXFLAGS="-O2 -std=gnu++17 -Xpreprocessor -fopenmp \
#               -I$(brew --prefix libomp)/include ..." \
#     CLI_LDFLAGS= \
#     CLI_LIBS="$(brew --prefix libomp)/lib/libomp.a -lpthread -lm"
CLI       := sqlite-ngt-cli
CLI_OBJ   := build-cli
CLI_SHELLFLAGS := -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE \
  -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_ENABLE_LOAD_EXTENSION=1 \
  -DSQLITE_ENABLE_COLUMN_METADATA -DSQLITE_EXTRA_INIT=sqlite3_ngt_static_init
CLI_LDFLAGS ?= -static-libstdc++ -static-libgcc
CLI_LIBS ?= $(shell $(CXX) -print-file-name=libgomp.a) -lpthread -lm -ldl

cli: $(CLI)

$(CLI): $(SOURCES) $(HEADERS) $(NGT_LIB) $(SQLITE_AMALG)
	rm -rf $(CLI_OBJ) && mkdir -p $(CLI_OBJ)
	@set -e; for s in $(SOURCES); do \
	  o=$(CLI_OBJ)/$$(basename $${s%.cpp}).o; \
	  echo "$(CXX) $(NGT_EXT_ARCH) -DSQLITE_CORE -c $$s -o $$o"; \
	  $(CXX) $(CXXFLAGS) $(NGT_EXT_ARCH) -DSQLITE_CORE $(NGT_CXXFLAGS) -c -o $$o $$s; \
	done
	$(CC) $(CFLAGS) $(CLI_SHELLFLAGS) -I$(SQLITE_AMALG) \
	  -c -o $(CLI_OBJ)/shell.o $(SQLITE_AMALG)/shell.c
	$(CC) $(CFLAGS) $(CLI_SHELLFLAGS) -I$(SQLITE_AMALG) \
	  -c -o $(CLI_OBJ)/sqlite3.o $(SQLITE_AMALG)/sqlite3.c
	$(CXX) $(CLI_LDFLAGS) -o $@ $(CLI_OBJ)/*.o $(NGT_LIB) $(CLI_LIBS)

# --- Python wheel -------------------------------------------------------
# Builds the platform wheel into python/dist/ (needs: python3 -m pip install
# build wheel).  The wheel is tagged linux_<arch>/macosx_<arch>; CI
# additionally runs auditwheel repair for PyPI-compliant manylinux tags
# with the runtime libraries (openblas, gfortran, gomp) vendored.
wheel:
	./python/build_wheel.sh

# --- Node.js npm package ------------------------------------------------
# Stages the current binary into js/bin/<platform>/ and packs the tarball
# (needs node/npm on PATH).  CI additionally stages from the repaired
# Linux wheels so the vendored runtime libraries ship in the tarball.
npm-pack:
	./js/build_npm.sh

# --- tests --------------------------------------------------------------
test: ngt.so sqlite3
	./test/run.sh

clean:
	rm -f ngt.so sqlite3 $(CLI)
	rm -rf $(NGT_DIR)/build $(CLI_OBJ) test/*.db
