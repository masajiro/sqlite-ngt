#!/bin/bash
# Build the Python wheel for the current platform.
#
#   python3 python/build_wheel.sh [--no-build]
#
#     --no-build   reuse the existing ngt.so (e.g. in CI after a separate
#                  build step with platform-specific flags)
#
# Output: python/dist/sqlite_ngt-<version>-py3-none-<platform>.whl
# Requires: python3 -m pip install build wheel
#
# The wheel is pure Python plus the extension binary as package data, so it
# builds tagged py3-none-any and is retagged here (linux_<arch> /
# macosx_<arch>).  On Linux CI, auditwheel repair afterwards converts that
# to a PyPI-compliant manylinux tag and vendors the runtime libraries
# (openblas, gfortran, gomp) into the wheel.
set -euo pipefail
cd "$(dirname "$0")/.."

if [ "${1:-}" != "--no-build" ]; then
  make ngt.so >/dev/null
fi

cp ngt.so python/sqlite_ngt/ngt.so
trap 'rm -f python/sqlite_ngt/ngt.so' EXIT

( cd python && rm -rf dist && python3 -m build --wheel >/dev/null )

python3 - <<'EOF'
import glob
import platform
import subprocess
import sys

wheels = glob.glob("python/dist/*.whl")
assert len(wheels) == 1, f"expected exactly one wheel, got {wheels}"

system = platform.system()
if system == "Linux":
    tag = f"linux_{platform.machine()}"
elif system == "Darwin":
    tag = f"macosx_11_0_{platform.machine()}"
else:
    sys.exit(f"build_wheel.sh: unsupported platform: {system}")

subprocess.check_call([sys.executable, "-m", "wheel", "tags",
                       "--platform-tag", tag, "--remove", wheels[0]])
print(f"build_wheel.sh: wheel tagged {tag}")
EOF
