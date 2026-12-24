#!/bin/bash
set -euo pipefail
git config --global --add safe.directory /src
mkdir -p /build && cp -a /opt/grparse-seed/. /build/
cd /src && sh scripts/stamp-sources.sh /build >/dev/null
cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGRPARSE_WERROR=ON -DGRPARSE_EMBED_TENSORRT=ON -DGRPARSE_NATIVE_TENSORRT=ON -DOpenCV_DIR=/opt/opencv/lib/cmake/opencv5 > /tmp/cmake.log || { tail -40 /tmp/cmake.log; exit 1; }
uname -m; getconf PAGESIZE; nproc
git apply scratch/variant.patch
cmake --build /build --target streaming-service-test --parallel "$(nproc)" | grep -E 'error:|FAILED|Linking'
if [ "$1" = whole ]; then
  bash scratch/measure.sh whole-move-busy 24 4
  REAL_COPY=1 bash scratch/measure.sh whole-copy-busy 24 4
else
  for n in 1 4 12; do
    CASE_ALONE=1 bash scratch/measure.sh "alone-move-$n-at-once" 60 $n
    CASE_ALONE=1 REAL_COPY=1 bash scratch/measure.sh "alone-copy-$n-at-once" 60 $n
  done
fi
