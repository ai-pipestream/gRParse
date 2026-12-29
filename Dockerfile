# syntax=docker/dockerfile:1.29

# The runtime base is swappable so a hardened mirror can slot in without a
# Dockerfile change, for example:
#   --build-arg GRPARSE_RUNTIME_IMAGE=docker.io/pipestreamai/dhi-nvidia-cuda:<tag>
# The runtime stage asks nothing of the base beyond glibc (matching or newer
# than the build stage's ubuntu26.04) and the CUDA runtime libraries on the
# loader path: no shell, no package manager, and no ldconfig run.
# The build stage starts from the local deps stage unless CI names a published
# seed image (see the seed stage below).
ARG GRPARSE_DEPS_IMAGE=deps
ARG GRPARSE_RUNTIME_IMAGE=nvidia/cuda:13.5.1-runtime-ubuntu26.04

FROM nvidia/cuda:13.5.1-devel-ubuntu26.04 AS deps
ARG GRPARSE_BUILD_JOBS=2
ENV CARGO_BUILD_JOBS=${GRPARSE_BUILD_JOBS}

# Native TensorRT runs the image models (OCR, layout, table structure, figure
# classes; src/tensorrt/) and the embeddings; keep the SDK aligned with this
# CUDA base.
ARG GRPARSE_TENSORRT_VERSION=11.4.0.106-1+cuda13.4
RUN apt-get update && apt-get install -y --no-install-recommends \
    libnvinfer-dev=${GRPARSE_TENSORRT_VERSION} \
    libnvinfer-headers-dev=${GRPARSE_TENSORRT_VERSION} \
    libnvinfer-safe-headers-dev=${GRPARSE_TENSORRT_VERSION} \
    libnvinfer11=${GRPARSE_TENSORRT_VERSION} \
    libnvonnxparsers-dev=${GRPARSE_TENSORRT_VERSION} \
    libnvonnxparsers11=${GRPARSE_TENSORRT_VERSION} \
    && rm -rf /var/lib/apt/lists/*
# cuDNN rides in the deps stage, and so in the published seed, instead of
# being downloaded (441 MB) by every build stage (#245). ONNX Runtime
# dlopens it at run time; the build stage only copies it into the closure.
RUN apt-get update && apt-get install -y --no-install-recommends libcudnn9-cuda-13 \
    && rm -rf /var/lib/apt/lists/*

ENV DEBIAN_FRONTEND=noninteractive
# cargo/rustc build the Rust tokenizers crate inside tokenizers-cpp, the
# hybrid chunker's hf/1 counter.
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates cargo cmake curl g++ git make ninja-build pkg-config rustc xz-utils \
    libcurl4-openssl-dev \
    && rm -rf /var/lib/apt/lists/*

# OpenCV is vendored from source instead of taken from the distro: the distro
# imgcodecs links GDAL, and GDAL links the distro poppler (GPL), which would
# put a copyleft PDF engine back into this Apache-2.0 image's library
# closure. This build carries only the modules the server uses, with no GDAL
# and the image codecs linked in statically.
ARG OPENCV_VERSION=5.0.0
ARG OPENCV_SHA256=b0528f5a1d379d59d4701cb28c36e22214cc51cf64594e5b56f2d3e6c0233095
# KleidiCV is what OpenCV resizes with on arm64; amd64 does not build it.
# OpenCV 5.0.0 would take release 26.03, which reads one row past the bottom of
# an image it makes slightly smaller, and gRParse dies when nothing is mapped
# there. 26.06 no longer does that but halves a picture with an odd side by the
# wrong filter; 26.12 does neither (opencv-resize-test). OpenCV builds without
# KleidiCV when its own download fails, so the archive comes from here and the
# build stops unless OpenCV names this release. KLEIDICV_SOURCE_PATH is no way
# to choose one: naming it turns KleidiCV off in OpenCV 5.0.0.
ARG KLEIDICV_VERSION=26.12
ARG KLEIDICV_SHA256=ff17518acdf96c2b94301d735ad969406b91c7f2ff4bab094149eae059e85702
RUN mkdir /tmp/kleidicv && cd /tmp/kleidicv && touch cmake-args \
 && if [ "$(uname -m)" = aarch64 ]; then \
      file="kleidicv-${KLEIDICV_VERSION}.tar.gz" \
      && curl -fsSLO --retry 5 --retry-delay 5 --retry-all-errors "https://gitlab.arm.com/kleidi/kleidicv/-/archive/${KLEIDICV_VERSION}/$file" \
      && echo "${KLEIDICV_SHA256}  $file" | sha256sum -c - \
      && echo "-DOPENCV_KLEIDICV_URL=file:///tmp/kleidicv/ -DKLEIDICV_SRC_COMMIT=${KLEIDICV_VERSION} -DKLEIDICV_SRC_HASH=$(md5sum < "$file" | cut -d ' ' -f 1)" > cmake-args; \
    fi
# This repository's own copy first (scripts/mirror-ort-archives.sh): GitHub
# refuses the archives it packs on request to a busy address with a 429 for
# minutes (#650). The checksum is the same either way.
RUN for from in \
      "https://github.com/ai-pipestream/gRParse/releases/download/ort-archives-1/opencv-${OPENCV_VERSION}.tar.gz" \
      "https://github.com/opencv/opencv/archive/refs/tags/${OPENCV_VERSION}.tar.gz"; do \
      curl -fsSL --retry 5 --retry-delay 5 --retry-all-errors -o /tmp/opencv.tar.gz "$from" && break; \
    done \
 && echo "${OPENCV_SHA256}  /tmp/opencv.tar.gz" | sha256sum -c - \
 && tar -xzf /tmp/opencv.tar.gz -C /tmp \
 && cmake -S "/tmp/opencv-${OPENCV_VERSION}" -B /tmp/opencv-build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/opencv \
      -DBUILD_LIST=core,imgproc,imgcodecs,geometry -DBUILD_SHARED_LIBS=ON \
      -DWITH_GDAL=OFF -DWITH_GTK=OFF -DWITH_QT=OFF -DWITH_FFMPEG=OFF -DWITH_GSTREAMER=OFF \
      -DWITH_V4L=OFF -DWITH_OPENEXR=OFF -DWITH_OPENCL=OFF -DWITH_IPP=OFF \
      -DWITH_JPEG=ON -DWITH_PNG=ON -DWITH_TIFF=ON -DWITH_OPENJPEG=ON \
      -DWITH_WEBP=OFF -DWITH_JASPER=OFF -DWITH_AVIF=OFF \
      -DBUILD_JPEG=ON -DBUILD_PNG=ON -DBUILD_TIFF=ON -DBUILD_OPENJPEG=ON -DBUILD_ZLIB=ON \
      -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_opencv_apps=OFF \
      $(cat /tmp/kleidicv/cmake-args) \
 && { [ ! -s /tmp/kleidicv/cmake-args ] || grep -Fx "KLEIDICV_HAL_VERSION:INTERNAL=${KLEIDICV_VERSION}" /tmp/opencv-build/CMakeCache.txt; } \
 && cmake --build /tmp/opencv-build --parallel ${GRPARSE_BUILD_JOBS} \
 && cmake --install /tmp/opencv-build \
 && rm -rf /tmp/opencv.tar.gz "/tmp/opencv-${OPENCV_VERSION}" /tmp/opencv-build /tmp/kleidicv

# The seed: one full build of this tree in the deps toolchain, pruned to
# its third-party objects by scripts/prune-seed.sh and kept under
# /opt/grparse-seed. publish-deps.yml publishes deps plus this tree as
# pipestreamai/grparse-deps:cuda-<arch>-<hash> (scripts/deps-hash.sh), and
# a build whose GRPARSE_DEPS_IMAGE names that image copies it into an empty
# /build, so a fresh runner compiles only this repository instead of gRPC and
# the other fetched dependencies. The sources are bind-mounted, not copied, so
# the image carries none of them. The configure line matches the build stage's.
FROM deps AS seed
ARG GRPARSE_BUILD_JOBS=2
WORKDIR /src
RUN --mount=type=bind,target=/src,rw \
    cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
      -DGRPARSE_WERROR=ON -DGRPARSE_EMBED_TENSORRT=ON -DGRPARSE_NATIVE_TENSORRT=ON -DOpenCV_DIR=/opt/opencv/lib/cmake/opencv5 \
 && cmake --build /build --target grparse-server grparse-stream-client grparse-embed-text grparse-tests --parallel ${GRPARSE_BUILD_JOBS} \
 && sh scripts/prune-seed.sh /build /opt/grparse-seed

# grparse-deps: end of seed inputs

FROM ${GRPARSE_DEPS_IMAGE} AS build
# ccache compiles the first-party sources (GRPARSE_COMPILER_LAUNCHER below;
# the fetched dependencies keep their compile commands, so a seeded /build
# keeps their objects). It is installed here and not in deps so the seed and
# its hash stay as they are. Its cache mount is keyed on flavor and
# architecture only, so every build scope shares it: ccache keys each object
# on its preprocessed source, flags and compiler, so an entry cannot go stale
# the way an object in a reused build tree can. A hosted CI runner, whose
# cache mounts start empty, restores and saves it (scripts/ccache-mount.sh).
RUN apt-get update && apt-get install -y --no-install-recommends ccache \
    && rm -rf /var/lib/apt/lists/*
ENV CCACHE_DIR=/ccache CCACHE_MAXSIZE=2G
ARG GRPARSE_BUILD_JOBS=2
ENV CARGO_BUILD_JOBS=${GRPARSE_BUILD_JOBS}
WORKDIR /src
COPY . .
# The cache id includes ABI-sensitive dependency versions. Update it whenever
# gRPC, ONNX Runtime, CUDA, the base toolchain, or a dependency patch under
# patches/ changes — a stale cache would keep an unpatched dependency tree.
# Two builders that share this cache mount (a developer build and a local CI
# run of the same Dockerfile) can leave each other's object files newer than
# the sources, and ninja then skips a recompile that was needed. Give a
# concurrent builder its own tree: --build-arg GRPARSE_BUILD_CACHE_SCOPE=ci
# suffixes the cache id; the default keeps the existing tree.
ARG GRPARSE_BUILD_CACHE_SCOPE=
# One build tree for each architecture: both build on one host under
# docker build --platform.
ARG TARGETARCH
# A /build that is still empty (a fresh runner, a new cache id) is first
# filled from /opt/grparse-seed when this stage starts from a seed image.
# Cache-mounted build trees outlive proto changes, and ninja cannot see a
# COPY-ed proto as newer than a cached generated header, so a content stamp
# decides: any proto change discards the staged and generated trees, which
# forces regeneration; everything else stays warm.
# Which tier labels the in-build ctest may skip (scripts/check-skips.sh,
# #247). No models, embedding bundle or emulators in this build, so those
# three; any other skip fails the build.
ARG GRPARSE_EXPECTED_SKIPS=models,embeddings,emulators
RUN --mount=type=cache,id=grparse-ubuntu26-cuda13.5-trt11.4-grpc1.84.1-ort1.30.0-cxx23-sessionep2-static1-simdutf9-ocv500-tokcpp2-ocrbackend3-reclimits1-${TARGETARCH}${GRPARSE_BUILD_CACHE_SCOPE},sharing=locked,target=/build \
    --mount=type=cache,id=grparse-ccache-cuda-${TARGETARCH},target=/ccache \
    if [ -d /opt/grparse-seed ] && [ ! -f /build/CMakeCache.txt ]; then \
      cp -a /opt/grparse-seed/. /build/ && echo "seed: /build seeded from /opt/grparse-seed"; \
    fi \
 && PROTO_SUM=$(cat *.proto collectors/*.proto $(find repository -name '*.proto' | sort) | sha256sum | cut -d' ' -f1) \
 && if [ "$(cat /build/.proto-sum 2>/dev/null)" != "$PROTO_SUM" ]; then \
      rm -rf /build/proto /build/generated && printf '%s' "$PROTO_SUM" > /build/.proto-sum; \
    fi \
 && sh scripts/stamp-sources.sh /build \
 && ccache --zero-stats \
 && cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
      -DGRPARSE_WERROR=ON -DGRPARSE_EMBED_TENSORRT=ON -DGRPARSE_NATIVE_TENSORRT=ON -DOpenCV_DIR=/opt/opencv/lib/cmake/opencv5 \
      -DGRPARSE_COMPILER_LAUNCHER=ccache \
 && cmake --build /build --target grparse-server grparse-stream-client grparse-embed-text grparse-tests --parallel ${GRPARSE_BUILD_JOBS} \
 && ccache --show-stats \
 && LD_LIBRARY_PATH=/opt/opencv/lib ctest --test-dir /build --output-on-failure -L grparse -LE "stack|eval|bench" -j "${GRPARSE_BUILD_JOBS}" \
      --output-junit /build/ctest-junit.xml \
 && sh scripts/check-skips.sh /build/ctest-junit.xml "${GRPARSE_EXPECTED_SKIPS}" \
 && mkdir -p /out \
 && cp /build/grparse-server /out/grparse-server \
 && cp /build/grparse-stream-client /out/grparse-stream-client \
 && cp /build/grparse-embed-text /out/grparse-embed-text \
 && cp /build/embedding-model-test /out/grparse-embedding-check \
 && cp /build/embedding-reference-test /out/grparse-embedding-reference \
 && cp /build/tensorrt-model-test /out/grparse-tensorrt-check \
 && cp -a /build/_deps/onnxruntime-src/lib /out/onnxruntime-lib

# Stage the runtime library closure. The runtime base is assumed minimal
# (hardened images carry no shell, no package manager, no ldconfig), so every
# shared library the binaries need ships from this stage, except two families
# the base must own: glibc (the loader and its libraries are inseparable) and
# the CUDA runtime math libraries (cublas, cufft, curand), which are the
# reason the base is a CUDA image at all. cuDNN comes from the deps stage
# only to be copied out here; ONNX Runtime dlopens it, so ldd alone would
# never surface it. The last line holds this image to the invariant the
# vendored OpenCV exists for: no poppler in the staged closure.
RUN libs="/usr/lib/$(uname -m)-linux-gnu" \
    && ls "$libs"/libcudnn.so.9* >/dev/null \
    && mkdir -p /out/runtime-libs \
    && cp -a "$libs"/libcudnn* /out/runtime-libs/ \
    && cp -a "$libs"/libnvinfer*.so* "$libs"/libnvonnxparser*.so* /out/runtime-libs/ \
    && for f in /out/grparse-server /out/grparse-stream-client /out/grparse-embed-text /out/grparse-embedding-check /out/grparse-embedding-reference \
                /out/grparse-tensorrt-check \
                /out/onnxruntime-lib/*.so* "$libs"/libcudnn*.so* \
                "$libs"/libnvinfer*.so* \
                "$libs"/libnvonnxparser*.so*; do \
         LD_LIBRARY_PATH=/out/onnxruntime-lib:/opt/opencv/lib ldd "$f" 2>/dev/null; \
       done \
       | awk '/=> \// {print $3}' | sort -u \
       | grep -v '^/usr/local/cuda' \
       | grep -v -E '/(libc|libm|libdl|libpthread|librt|libresolv|libnsl|libutil|libanl)\.so' \
       | while read -r lib; do cp -L "$lib" /out/runtime-libs/; done \
    && ls /out/runtime-libs | wc -l \
    && mkdir -p /out/tensorrt-cache \
    && test "$(ls /out/runtime-libs | grep -c '^libpoppler')" = 0

# LD_LIBRARY_PATH stands in for ldconfig, and the numeric USER works with or
# without a passwd entry (65532 is the conventional nonroot uid in hardened
# images).
FROM ${GRPARSE_RUNTIME_IMAGE} AS runtime-amd64

# The CUDA base asks the container toolkit for a driver as new as its own
# CUDA minor, or a data-center branch. A Jetson's driver comes with JetPack
# and is neither (JetPack 7.2 reports CUDA 13.2), though CUDA runs every 13.x
# program on every 13.x driver. So on arm64 the image asks for the major.
FROM ${GRPARSE_RUNTIME_IMAGE} AS runtime-arm64
ENV NVIDIA_REQUIRE_CUDA=cuda>=13.0
# A Jetson's GPU takes its memory from the system, where a shortage gets a
# process killed instead of failing an allocation. So pages and the model
# load wait until the host has this much free (include/grparse/host_memory_gate.h).
# From an Orin Nano: the models took 1250 MiB, the first page 330 MiB, and the
# kernel kills with some 100 MiB still free, which it keeps for itself.
ENV GRPARSE_PAGE_MEMORY_MIB=768 GRPARSE_STARTUP_MEMORY_MIB=1536

FROM runtime-${TARGETARCH}
# The commit this image was built from, so a consumer (the corpus eval's run
# record, for one) can read it from a local build as it does from a published
# one, where publish.yml sets the same label. CI passes the commit SHA.
ARG GRPARSE_REVISION=
LABEL org.opencontainers.image.revision=${GRPARSE_REVISION}
# MALLOC_ARENA_MAX: glibc gives threads their own heaps, up to eight per core,
# and each holds on to what one large document needed (README, "Memory").
ENV MALLOC_ARENA_MAX=2 \
    GRPARSE_LISTEN_ADDRESS=0.0.0.0:50051 GRPARSE_MODELS_DIR=/models GRPARSE_PAGE_WORKERS=2 GRPARSE_CUDA_DEVICE=0 \
    LD_LIBRARY_PATH=/usr/local/lib
# The base carries no CA bundle, and libcurl (https S3, HTTP and storage
# sources and targets) refuses every TLS peer without one; the build stage's
# ca-certificates bundle is the one its tests verified against.
COPY --from=build /etc/ssl/certs/ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY --from=build /out/runtime-libs/ /usr/local/lib/
COPY --from=build /out/onnxruntime-lib/ /usr/local/lib/
# An empty engine cache directory owned by the container user. The cache is
# off unless GRPARSE_TENSORRT_CACHE_DIR names a directory; a named volume
# mounted here comes up writable by 65532 (Docker initializes a fresh named
# volume from the image's directory, owner included). A bind mount does not
# inherit anything: chown it to 65532 on the host.
COPY --from=build --chown=65532:65532 /out/tensorrt-cache /var/cache/tensorrt
COPY --from=build /out/grparse-server /usr/local/bin/grparse-server
COPY --from=build /out/grparse-stream-client /usr/local/bin/grparse-stream-client
COPY --from=build /out/grparse-embed-text /usr/local/bin/grparse-embed-text
COPY --from=build /out/grparse-embedding-check /usr/local/bin/grparse-embedding-check
COPY --from=build /out/grparse-embedding-reference /usr/local/bin/grparse-embedding-reference
# Every model file as a TensorRT engine against the ONNX Runtime CPU
# reference; the GPU suite runs it (scripts/test/gpu-placement-cuda-test.sh).
COPY --from=build /out/grparse-tensorrt-check /usr/local/bin/grparse-tensorrt-check
USER 65532:65532
EXPOSE 50051
ENTRYPOINT ["/usr/local/bin/grparse-server"]
