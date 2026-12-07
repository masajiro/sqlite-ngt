#!/bin/bash
# Stage the extension binary into js/bin/<platform>/ and pack the npm
# package.
#
#   js/build_npm.sh [--no-build] [--src DIR]
#
#     --no-build   reuse the existing ngt.so (e.g. in CI after a separate
#                  build step with platform-specific flags)
#     --src DIR    stage the binary from DIR instead of the repository root;
#                  DIR must contain ngt.so or ngt.dylib and may contain a
#                  .libs/ directory (the repaired Linux wheels carry the
#                  vendored openblas/gfortran/libgomp there, whose $ORIGIN
#                  RPATH keeps working when copied next to the binary)
#
# Output: js/sqlite-ngt-<version>.tgz
# Requires: node/npm on PATH; patchelf when staging a repaired Linux wheel
# (the vendored .libs layout needs the binary's RPATH rewritten)
set -euo pipefail
cd "$(dirname "$0")/.."

NO_BUILD=0
SRC=""
while [ $# -gt 0 ]; do
  case "$1" in
    --no-build) NO_BUILD=1 ;;
    --src) SRC="$2"; shift ;;
    *) echo "usage: $0 [--no-build] [--src DIR]" >&2; exit 2 ;;
  esac
  shift
done

if [ -n "$SRC" ]; then
  SRC="$(cd "$SRC" && pwd)"
else
  if [ "$NO_BUILD" -eq 0 ]; then
    make ngt.so >/dev/null
  fi
  SRC="$(pwd)"
fi

case "$(uname -s)-$(uname -m)" in
  Linux-x86_64)  NAME=linux-x64;    FILE=ngt.so ;;
  Linux-aarch64) NAME=linux-arm64;  FILE=ngt.so ;;
  Darwin-arm64)  NAME=darwin-arm64; FILE=ngt.dylib ;;
  *) echo "build_npm.sh: unsupported platform: $(uname -s)-$(uname -m)" >&2; exit 1 ;;
esac

if [ -f "$SRC/ngt.so" ]; then
  BIN="$SRC/ngt.so"
elif [ -f "$SRC/ngt.dylib" ]; then
  BIN="$SRC/ngt.dylib"
else
  echo "build_npm.sh: no ngt.so/ngt.dylib in $SRC" >&2
  exit 1
fi

rm -rf "js/bin/$NAME"
mkdir -p "js/bin/$NAME"
cp "$BIN" "js/bin/$NAME/$FILE"
if [ -d "$SRC/.libs" ]; then
  # Vendored runtime libraries (repaired Linux wheels): keep them next to
  # the binary.  In the wheel the binary's RPATH is
  # $ORIGIN/../sqlite_ngt.libs (auditwheel puts the libraries at the wheel
  # root), which does not resolve from bin/<platform>/, so rewrite it to
  # the staged location.
  cp -r "$SRC/.libs" "js/bin/$NAME/.libs"
  if ! command -v patchelf >/dev/null; then
    echo "build_npm.sh: patchelf is required to relocate the vendored .libs" >&2
    exit 1
  fi
  patchelf --set-rpath '$ORIGIN/.libs' "js/bin/$NAME/$FILE"
fi

( cd js && npm pack --pack-destination . >/dev/null )
echo "build_npm.sh: staged js/bin/$NAME/ ($([ -d "js/bin/$NAME/.libs" ] && echo 'with vendored .libs' || echo 'no vendored .libs'))"
ls js/sqlite-ngt-*.tgz
