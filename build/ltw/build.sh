#!/bin/bash
# Builds LTW with patches/ltw-*.patch, and gles/mgx11.c, for a phone test:
#   build/ltw/build.sh /out
# Runs in Pocket Foundry's runtime image (runtime/build.sh's pocketfoundry-build), whose toolchain.sh it takes from the
# app checkout this repo is a submodule of. Writes /out/libltw.so and /out/libmgx11.so, and LTW's checkout to
# /out/ltw-src.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
drivers=$(cd "$here/../.." && pwd)
runtime=$(cd "$drivers/../.." && pwd)
out=$(mkdir -p "$1" && cd "$1" && pwd)
ref=0d2adfb90f25dba459f6281c0170df09b4f49e8f
patches="shader-source-pieces bool-vector-from-one-bool bc-read-back index-trees-only-for-outputs discard-new-storage vector-comparisons sampler-lod-bias"
# The runtime image has no git: LTW is fetched here, into the output folder.
src=$out/ltw-src
rm -rf "$src" && mkdir -p "$src"
git -C "$src" init -q
git -C "$src" remote add origin https://github.com/MojoLauncher/LTW.git
git -C "$src" fetch -q --depth 1 origin $ref
git -C "$src" checkout -q --detach FETCH_HEAD
docker run --rm --platform linux/arm64 -e RUNTIME=/runtime -e PATCHES="$patches" \
    -v "$runtime:/runtime:ro" -v "$drivers:/drivers:ro" -v "$out:/out" pocketfoundry-build bash -c '
set -euo pipefail
. /runtime/toolchain.sh
rm -rf /work && mkdir -p /work/src
tar -C /out/ltw-src --exclude=.git -cf - . | tar -C /work/src -xf -
cd /work/src
for p in $PATCHES; do patch -p1 --forward --fuzz=0 -s --batch < /drivers/patches/ltw-$p.patch; done
cd ltw/src/main/tinywrapper
cmake -S . -B build -G Ninja $CMAKE_CROSS -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SHARED_LINKER_FLAGS="-static-libstdc++ -static-libgcc" > /out/cmake.log 2>&1 || { tail -40 /out/cmake.log; exit 1; }
ninja -C build > /out/ninja.log 2>&1 || { grep -B2 -A8 -m5 error /out/ninja.log; exit 1; }
cp build/libltw.so /out/
$CC -O2 -shared -fPIC -fvisibility=hidden -Wall -Werror -o /out/libmgx11.so /drivers/gles/mgx11.c \
    -ldl -lX11 -lxcb -lxcb-dri3 -lxcb-present -lpthread
$STRIP --strip-unneeded /out/libltw.so /out/libmgx11.so
ls -la /out/*.so'
