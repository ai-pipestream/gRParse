#!/bin/bash
set -euo pipefail
git config --global --add safe.directory /src
mkdir -p /build && cp -a /opt/grparse-seed/. /build/
cd /src && sh scripts/stamp-sources.sh /build >/dev/null
cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGRPARSE_WERROR=ON -DGRPARSE_EMBED_TENSORRT=ON -DGRPARSE_NATIVE_TENSORRT=ON -DOpenCV_DIR=/opt/opencv/lib/cmake/opencv5 > /tmp/cmake.log || { tail -40 /tmp/cmake.log; exit 1; }
cmake --build /build --target streaming-service-test --parallel "$(nproc)" | tail -5
uname -m; getconf PAGESIZE; nproc
bash scratch/measure.sh whole-move 10 1
bash scratch/measure.sh whole-move-busy 16 4
python3 scratch/variant.py
cmake --build /build --target streaming-service-test --parallel "$(nproc)" | tail -3
CASE_ALONE=1 bash scratch/measure.sh alone-move 40 1
CASE_ALONE=1 bash scratch/measure.sh alone-move-busy 40 4
CASE_ALONE=1 REAL_COPY=1 bash scratch/measure.sh alone-copy 40 1
CASE_ALONE=1 REAL_COPY=1 bash scratch/measure.sh alone-copy-busy 40 4
REAL_COPY=1 bash scratch/measure.sh whole-copy 10 1
REAL_COPY=1 bash scratch/measure.sh whole-copy-busy 16 4
