#!/usr/bin/env bash
#
# Daedalus Engine - Linux build
#
# Platform detection is automatic (see the root CMakeLists.txt), so
# -DPLATFORM_LINUX=ON is no longer needed.
#
# NOTE: the D3D12 backend is Windows-only. On Linux this builds the window
# system and the RHI public layer; the Vulkan backend arrives in M5.
#
# NOTE: keep this file ASCII-only, for the same class of reasons documented
# in engine/cmake/README.md.

set -euo pipefail

# Go to the repository root (this file lives in scripts/).
# Every path below is relative to the root, so running this from elsewhere
# would otherwise configure the wrong tree.
cd "$(dirname "$(readlink -f "$0")")/.."

echo "[build] updating submodules"
git submodule update --init --recursive

echo "[build] configuring"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug

echo "[build] building"
cmake --build build --config Debug -j "$(nproc)"

echo
echo "[build] OK - executables are in build/bin/"
if [ -x build/bin/rhi_probe ]; then
    echo "[verify] running rhi_probe"
    ./build/bin/rhi_probe
fi
