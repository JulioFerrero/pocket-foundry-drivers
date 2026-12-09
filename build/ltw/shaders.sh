#!/bin/bash
# Translates every shader of a Factorio data/core/graphics/shaders copy as LTW's glShaderSource does, and checks each
# result is GLSL ES 3.20 glslangValidator takes; with "time", how long each took instead:
#   LTW=/path/to/patched/LTW build/ltw/shaders.sh /path/to/shaders /out [time]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
shaders=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
ltw=${LTW:?LTW=/path/to/a patched LTW checkout}
docker run --rm --platform linux/arm64 -e MODE="${3:-check}" -v "$ltw:/ltw:ro" -v "$shaders:/shaders:ro" \
    -v "$here:/harness:ro" -v "$out:/out" pocketfoundry-build bash -c '
set -uo pipefail
command -v glslangValidator >/dev/null || { apt-get update -qq >/dev/null && apt-get install -y -qq glslang-tools >/dev/null; }
rm -rf /work && mkdir -p /work /out/translated
cp -r /ltw/ltw/src/main/tinywrapper /work/ltw
cmake -S /work/ltw -B /work/build -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1 &&
    ninja -C /work/build glsl_optimizer vgpu_shaderconv >/out/harness-build.log 2>&1 || { tail -30 /out/harness-build.log; exit 1; }
gcc -O1 -c -o /work/harness.o /harness/harness.c &&
    g++ -o /work/harness /work/harness.o $(find /work/build -name libglsl_optimizer.a) \
        $(find /work/build -name libvgpu_shaderconv.a) -lpthread || exit 1
ok=0; bad=0; none=0; : > /out/failures.txt; : > /out/times.txt
for f in /shaders/*.vert /shaders/*.frag; do
    stage=${f##*.}; name=$(basename "$f")
    s=$(date +%s%N)
    if ! /work/harness "$stage" "$f" "/out/translated/$name" > "/out/translated/$name.err" 2>&1; then
        none=$((none + 1)); echo "== $name: LTW gave nothing" >> /out/failures.txt; continue
    fi
    echo "$(( ($(date +%s%N) - s) / 1000000 )) ms $(wc -c < /out/translated/$name) bytes $name" >> /out/times.txt
    [ "$MODE" = time ] && continue
    if glslangValidator -S "$stage" "/out/translated/$name" > "/out/translated/$name.check" 2>&1; then ok=$((ok + 1))
    else bad=$((bad + 1)); { echo "== $name"; grep -m3 ERROR "/out/translated/$name.check"; } >> /out/failures.txt; fi
done
sort -rn -k3 /out/times.txt -o /out/times.txt
echo "valid $ok, invalid $bad, not translated $none; biggest:"; head -3 /out/times.txt'
