# The third-party code every build fetches or finds, pinned where it is
# fetched: RapidOcrOnnx and its patches, ONNX Runtime, the decoders, the
# tokenizers, gRPC. The libraries built straight from them are here too: miniz,
# and rapidocr with the provider hook its patched nets call. scripts/deps-hash.sh
# hashes the pins of CMakeLists.txt and then of cmake/ in name order, so a new
# order here, or a file name that sorts elsewhere among the files with pins,
# orphans every published seed.

include(FetchContent)

# RapidOcrOnnx 1.2.3 is the maintained C++ RapidOCR implementation.  Its
# upstream CMake project expects locally bundled dependencies, so this project
# builds the same sources against the pinned ONNX Runtime below.  The patch
# reroutes each net's execution-provider setup through grparse_session_ep.h so
# CUDA, OpenVINO, and CPU share one decision point; the server refuses to start
# if the hook never ran (a stale unpatched dependency cache).
FetchContent_Declare(rapidocr SOURCE_SUBDIR disabled
  GIT_REPOSITORY https://github.com/RapidAI/RapidOcrOnnx.git
  # Deliberately pinned behind upstream head: the commits since add only
  # DirectML/GPU/C-API features this build does not use, and the session-ep
  # patch below is written against these sources (it does not apply at
  # head). Re-pin only together with a patch rebase.
  GIT_TAG 9de89a6934cd962b80db6ab8ad5627e06a709764
  # checkout -- src and include first so the step is idempotent: FetchContent
  # re-runs the patch step whenever the subbuild re-executes, including on
  # cached trees that are already patched.
  PATCH_COMMAND git checkout -- src include
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-session-ep.patch"
        # OpenCV 5 moved minAreaRect and getPerspectiveTransform into the
        # geometry module, and the opencv.hpp umbrella does not include that
        # module, so the sources that call them include it themselves.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-opencv5-geometry.patch"
        # The angle and recognition nets run line crops in batches
        # (grparse::ocr_batch_size, GRPARSE_OCR_BATCH).
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-batched-nets.patch"
        # The angle model's page vote counts only crops it is at least 0.9
        # sure of, PaddleOCR's own threshold.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-confident-angle-vote.patch"
        # Line crops cut from the page in place, the debug result image built
        # only when saved, and recognizer scores decoded in place.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-ocr-copies.patch"
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-shape-buckets.patch"
        # The nets run through grparse::InferenceModel: an ONNX Runtime
        # session on the cpu flavor, native TensorRT on the cuda flavor; a
        # startup prewarm for backends that need one.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-model-backend.patch"
        # A line narrower or wider than the recognizer's shape range is
        # padded or resized into it (grparse::ocr_rec_min_width and
        # ocr_rec_max_width; no limit on ONNX Runtime).
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-rec-width-limits.patch"
        # A backend that reduces the recognizer's scores on the device hands
        # back each time step's best class and score; the decode reads those
        # (grparse::ocr_rec_reduced).
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-reduced-scores.patch"
        # The direction net batches by grparse::ocr_direction_batch_size: a
        # page's crops per call where the backend takes any batch as it comes.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-direction-batch.patch"
        # The detector hands the model its page as bytes; a backend that
        # normalizes on its device does, the others normalize on the host
        # as before (grparse::InferenceModel::run_image).
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-device-normalize.patch"
        # The direction net hands its crops over as bytes the same way.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-direction-bytes.patch"
        # And the recognizer its lines, each with its valid width: the
        # padding past it is zero after normalization.
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/rapidocr-recognition-bytes.patch")
FetchContent_MakeAvailable(rapidocr)
# FetchContent only patches when it populates, so a dependency tree cached
# before the patch existed would build the upstream provider wiring and the
# configured EP could silently degrade.  Fail the configure instead.
foreach(patched_net DbNet AngleNet CrnnNet)
  file(READ "${rapidocr_SOURCE_DIR}/src/${patched_net}.cpp" GRPARSE_NET_SOURCE)
  string(FIND "${GRPARSE_NET_SOURCE}" "grparse::append_execution_provider" GRPARSE_HOOK_AT)
  if(GRPARSE_HOOK_AT EQUAL -1)
    message(FATAL_ERROR "${patched_net}.cpp is unpatched: the rapidocr source tree predates "
      "patches/rapidocr-session-ep.patch. Delete _deps/rapidocr-* from the build directory "
      "(or the docker build cache) and re-run CMake.")
  endif()
endforeach()
unset(GRPARSE_NET_SOURCE)
# The session-pointer default the session-ep patch added is gone with the
# model-backend patch (the nets own a grparse::InferenceModel); the
# model-backend check below covers a tree cached before either.
# The patch also reroutes the nets' session construction through grparse's
# retrying builder; a tree cached with only the older hunks would pass the
# checks above and still build bare `new Ort::Session` calls that die on the
# first provider failure.  Fail the configure instead, same remedy.
file(READ "${rapidocr_SOURCE_DIR}/src/DbNet.cpp" GRPARSE_DBNET_SOURCE)
# make_rapidocr_model (patches/rapidocr-model-backend.patch) builds through
# that retrying builder on ONNX Runtime and natively on TensorRT.
string(FIND "${GRPARSE_DBNET_SOURCE}" "grparse::make_rapidocr_model" GRPARSE_DBNET_BUILDER_AT)
if(GRPARSE_DBNET_BUILDER_AT EQUAL -1)
  message(FATAL_ERROR "src/DbNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-model-backend.patch. Delete _deps/rapidocr-* from "
    "the build directory (or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_DBNET_SOURCE)
# A tree cached before the width-limits patch would hand native TensorRT a
# line outside its recognizer profiles and fail that page.
file(READ "${rapidocr_SOURCE_DIR}/src/CrnnNet.cpp" GRPARSE_CRNN_SOURCE)
string(FIND "${GRPARSE_CRNN_SOURCE}" "grparse::ocr_rec_max_width" GRPARSE_CRNN_LIMITS_AT)
if(GRPARSE_CRNN_LIMITS_AT EQUAL -1)
  message(FATAL_ERROR "src/CrnnNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-rec-width-limits.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
# A tree cached before the reduced-scores patch would read a reduced output
# as scores per class and decode garbage.
# A tree cached before the recognition-bytes patch would normalize every
# line on the host and upload the float tensor.
string(FIND "${GRPARSE_CRNN_SOURCE}" "model->run_image" GRPARSE_CRNN_IMAGE_AT)
if(GRPARSE_CRNN_IMAGE_AT EQUAL -1)
  message(FATAL_ERROR "src/CrnnNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-recognition-bytes.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
string(FIND "${GRPARSE_CRNN_SOURCE}" "grparse::ocr_rec_reduced" GRPARSE_CRNN_REDUCED_AT)
if(GRPARSE_CRNN_REDUCED_AT EQUAL -1)
  message(FATAL_ERROR "src/CrnnNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-reduced-scores.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_CRNN_SOURCE)
# The geometry include is a separate patch; a tree cached before it existed
# fails to compile DbNet.cpp with OpenCV 5.  Fail the configure instead.
# A tree cached before the batching patch existed would build and quietly
# read one crop per call.  Fail the configure instead, same remedy.
file(READ "${rapidocr_SOURCE_DIR}/src/CrnnNet.cpp" GRPARSE_CRNN_SOURCE)
string(FIND "${GRPARSE_CRNN_SOURCE}" "getTextLineBatch" GRPARSE_CRNN_BATCH_AT)
if(GRPARSE_CRNN_BATCH_AT EQUAL -1)
  message(FATAL_ERROR "src/CrnnNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-batched-nets.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_CRNN_SOURCE)
file(READ "${rapidocr_SOURCE_DIR}/src/AngleNet.cpp" GRPARSE_ANGLE_SOURCE)
# A tree cached before the direction-batch patch would classify one crop per
# call on the Level Zero runtime, paying its launch latency per crop.
string(FIND "${GRPARSE_ANGLE_SOURCE}" "grparse::ocr_direction_batch_size" GRPARSE_ANGLE_BATCH_AT)
if(GRPARSE_ANGLE_BATCH_AT EQUAL -1)
  message(FATAL_ERROR "src/AngleNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-direction-batch.patch. Delete _deps/rapidocr-* from the build "
    "directory (or the docker build cache) and re-run CMake.")
endif()
# A tree cached before the direction-bytes patch would normalize the crops
# on the host and upload the float tensor.
string(FIND "${GRPARSE_ANGLE_SOURCE}" "model->run_image" GRPARSE_ANGLE_IMAGE_AT)
if(GRPARSE_ANGLE_IMAGE_AT EQUAL -1)
  message(FATAL_ERROR "src/AngleNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-direction-bytes.patch. Delete _deps/rapidocr-* from the build "
    "directory (or the docker build cache) and re-run CMake.")
endif()
string(FIND "${GRPARSE_ANGLE_SOURCE}" "kFlipScore" GRPARSE_ANGLE_VOTE_AT)
if(GRPARSE_ANGLE_VOTE_AT EQUAL -1)
  message(FATAL_ERROR "src/AngleNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-confident-angle-vote.patch. Delete _deps/rapidocr-* from the build "
    "directory (or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_ANGLE_SOURCE)
file(READ "${rapidocr_SOURCE_DIR}/src/CrnnNet.cpp" GRPARSE_CRNN_SOURCE)
string(FIND "${GRPARSE_CRNN_SOURCE}" "decodeScores" GRPARSE_CRNN_DECODE_AT)
if(GRPARSE_CRNN_DECODE_AT EQUAL -1)
  message(FATAL_ERROR "src/CrnnNet.cpp is unpatched: the rapidocr source tree is from before "
    "patches/rapidocr-ocr-copies.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_CRNN_SOURCE)
file(READ "${rapidocr_SOURCE_DIR}/src/DbNet.cpp" GRPARSE_DBNET_SOURCE)
string(FIND "${GRPARSE_DBNET_SOURCE}" "ocr_pad_replicate" GRPARSE_DBNET_BUCKETS_AT)
if(GRPARSE_DBNET_BUCKETS_AT EQUAL -1)
  message(FATAL_ERROR "src/DbNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-shape-buckets.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_DBNET_SOURCE)
# A tree cached before the device-normalize patch would normalize every page
# on the host and upload the float tensor.
file(READ "${rapidocr_SOURCE_DIR}/src/DbNet.cpp" GRPARSE_DBNET_SOURCE)
string(FIND "${GRPARSE_DBNET_SOURCE}" "model->run_image" GRPARSE_DBNET_IMAGE_AT)
if(GRPARSE_DBNET_IMAGE_AT EQUAL -1)
  message(FATAL_ERROR "src/DbNet.cpp is unpatched: the rapidocr source tree predates "
    "patches/rapidocr-device-normalize.patch. Delete _deps/rapidocr-* from the build directory "
    "(or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_DBNET_SOURCE)
file(READ "${rapidocr_SOURCE_DIR}/include/DbNet.h" GRPARSE_DBNET_HEADER)
string(FIND "${GRPARSE_DBNET_HEADER}" "opencv2/geometry.hpp" GRPARSE_DBNET_GEOMETRY_AT)
if(GRPARSE_DBNET_GEOMETRY_AT EQUAL -1)
  message(FATAL_ERROR "include/DbNet.h is unpatched: the rapidocr source tree is older "
    "than patches/rapidocr-opencv5-geometry.patch. Delete _deps/rapidocr-* from the build "
    "directory (or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_DBNET_HEADER)

# Which ONNX Runtime binary package to link.  `cuda` is Microsoft's NVIDIA GPU
# release.  `openvino` takes headers from the matching official release and
# libraries from Intel's PyPI wheel — the only prebuilt Linux distribution of
# the OpenVINO execution provider — which bundles OpenVINO 2025.4.1 and its
# Intel GPU/CPU/NPU plugins.  `cpu` is Microsoft's plain CPU release, the only
# package published for both x86_64 and aarch64, and what the multi-arch
# Dockerfile.cpu image links.
# Microsoft's ONNX Runtime release downloads have answered 404 since
# github.com/microsoft/onnxruntime went offline on 2026-11-17.  Every archive
# below is also kept, byte for byte, as an asset of this repository's
# `ort-archives-1` release (scripts/mirror-ort-archives.sh, recovered from the
# 2026-11-16 deps seeds), and that copy is tried first.  URL_HASH is the same
# checksum either way, so a mirror can only ever serve the exact pinned file.
set(GRPARSE_ORT_MIRROR
  "https://github.com/ai-pipestream/gRParse/releases/download/ort-archives-1")
set(GRPARSE_ORT_PACKAGE "cuda" CACHE STRING
  "ONNX Runtime package to link: cuda, openvino, or cpu")
if(GRPARSE_ORT_PACKAGE STREQUAL "cuda" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  # There is no aarch64 GPU release of ONNX Runtime, and none is needed: with
  # native TensorRT a CUDA selection creates no ONNX Runtime session for an
  # image model (cmake/TensorRt.cmake). The library is linked for its API and
  # for the CPU reference of tensorrt-model-test.
  if(NOT GRPARSE_NATIVE_TENSORRT)
    message(FATAL_ERROR "GRPARSE_ORT_PACKAGE=cuda on ${CMAKE_SYSTEM_PROCESSOR} needs "
      "-DGRPARSE_NATIVE_TENSORRT=ON: ONNX Runtime has no CUDA provider for it")
  endif()
  FetchContent_Declare(onnxruntime
    URL "${GRPARSE_ORT_MIRROR}/onnxruntime-linux-aarch64-1.30.0.tgz"
        https://github.com/microsoft/onnxruntime/releases/download/v1.30.0/onnxruntime-linux-aarch64-1.30.0.tgz
    URL_HASH SHA256=e16a27a8ed330bbc698df7330b0cf56e722f354e3bcc92118682c74ef3c3e3da
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(onnxruntime)
  set(GRPARSE_ORT_LIBRARY "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so")
elseif(GRPARSE_ORT_PACKAGE STREQUAL "cuda")
  FetchContent_Declare(onnxruntime
    URL "${GRPARSE_ORT_MIRROR}/onnxruntime-linux-x64-gpu_cuda13-1.30.0.tgz"
        https://github.com/microsoft/onnxruntime/releases/download/v1.30.0/onnxruntime-linux-x64-gpu_cuda13-1.30.0.tgz
    URL_HASH SHA256=382d79133112388cf94ce5855789b7c9bef12bef76a08b6b277e5a317213adcd
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(onnxruntime)
  set(GRPARSE_ORT_LIBRARY "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so")
elseif(GRPARSE_ORT_PACKAGE STREQUAL "openvino")
  FetchContent_Declare(onnxruntime
    URL "${GRPARSE_ORT_MIRROR}/onnxruntime-linux-x64-1.24.1.tgz"
        https://github.com/microsoft/onnxruntime/releases/download/v1.24.1/onnxruntime-linux-x64-1.24.1.tgz
    URL_HASH SHA256=9142552248b735920f9390027e4512a2cacf8946a1ffcbe9071a5c210531026f
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(GRPARSE_ORTOV_WHEEL_NAME
    "onnxruntime_openvino-1.24.1-cp312-cp312-manylinux_2_28_x86_64.whl")
  FetchContent_Declare(onnxruntime_openvino_wheel
    URL "https://files.pythonhosted.org/packages/50/cf/17ba72de2df0fcba349937d2788f154397bbc2d1a2d67772a97e26f6bc5f/${GRPARSE_ORTOV_WHEEL_NAME}"
    URL_HASH SHA256=d617fac2f59a6ab5ea59a788c3e1592240a129642519aaeaa774761dfe35150e
    DOWNLOAD_NO_EXTRACT TRUE)
  FetchContent_MakeAvailable(onnxruntime onnxruntime_openvino_wheel)
  set(GRPARSE_ORT_OPENVINO_LIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/ort-openvino/onnxruntime/capi")
  if(NOT EXISTS "${GRPARSE_ORT_OPENVINO_LIB_DIR}/libonnxruntime.so.1.24.1")
    file(ARCHIVE_EXTRACT
      INPUT "${onnxruntime_openvino_wheel_SOURCE_DIR}/${GRPARSE_ORTOV_WHEEL_NAME}"
      DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/ort-openvino"
      PATTERNS "onnxruntime/capi/lib*")
  endif()
  # The wheel ships only the fully versioned name; the SONAME is the .so.1.
  file(CREATE_LINK "libonnxruntime.so.1.24.1"
    "${GRPARSE_ORT_OPENVINO_LIB_DIR}/libonnxruntime.so.1" SYMBOLIC)
  set(GRPARSE_ORT_LIBRARY "${GRPARSE_ORT_OPENVINO_LIB_DIR}/libonnxruntime.so.1")
elseif(GRPARSE_ORT_PACKAGE STREQUAL "cpu")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(GRPARSE_ORT_CPU_ARCH "aarch64")
    set(GRPARSE_ORT_CPU_SHA256
      "e16a27a8ed330bbc698df7330b0cf56e722f354e3bcc92118682c74ef3c3e3da")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(GRPARSE_ORT_CPU_ARCH "x64")
    set(GRPARSE_ORT_CPU_SHA256
      "a5ed5a3cac51fbb2e90da632ae43d19212faaa20e76484e62bcb7c23ddb3b3fd")
  else()
    message(FATAL_ERROR "GRPARSE_ORT_PACKAGE=cpu: no ONNX Runtime CPU release "
      "for ${CMAKE_SYSTEM_PROCESSOR} (x86_64 and aarch64 only)")
  endif()
  FetchContent_Declare(onnxruntime
    URL "${GRPARSE_ORT_MIRROR}/onnxruntime-linux-${GRPARSE_ORT_CPU_ARCH}-1.30.0.tgz"
        https://github.com/microsoft/onnxruntime/releases/download/v1.30.0/onnxruntime-linux-${GRPARSE_ORT_CPU_ARCH}-1.30.0.tgz
    URL_HASH SHA256=${GRPARSE_ORT_CPU_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(onnxruntime)
  set(GRPARSE_ORT_LIBRARY "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so")
else()
  message(FATAL_ERROR "GRPARSE_ORT_PACKAGE must be cuda, openvino, or cpu")
endif()

add_library(onnxruntime SHARED IMPORTED GLOBAL)
set_target_properties(onnxruntime PROPERTIES
  IMPORTED_LOCATION "${GRPARSE_ORT_LIBRARY}"
  INTERFACE_INCLUDE_DIRECTORIES "${onnxruntime_SOURCE_DIR}/include")

# ZXing decodes barcode/QR payloads from figure crops (E3).  Readers only:
# the server never generates barcodes.
set(ZXING_READERS ON CACHE BOOL "" FORCE)
set(ZXING_WRITERS OFF CACHE BOOL "" FORCE)
set(ZXING_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZXING_BLACKBOX_TESTS OFF CACHE BOOL "" FORCE)
set(ZXING_UNIT_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zxing
  GIT_REPOSITORY https://github.com/zxing-cpp/zxing-cpp.git
  # 3.x needs C++20 in its public headers, which the project now builds as.
  GIT_TAG v3.2.2
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(zxing)

# yaml-cpp backs the YAML document export: the document's canonical JSON
# re-emitted in block style. Nothing parses YAML at runtime, and none of the
# optional tooling is built.
set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(yaml-cpp
  GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
  GIT_TAG yaml-cpp-0.9.0
  GIT_SHALLOW TRUE)
# 0.9.0 needs neither the 0.8.0-era <cstdint> backport patch (fixed
# upstream) nor the CMake 4 policy floor (it declares 3.5...3.30).
FetchContent_MakeAvailable(yaml-cpp)

# simdutf provides runtime-dispatched vector kernels (AVX-512/AVX2/SSE on
# x86-64, NEON on aarch64) for the base64 hot paths: every uploaded document
# decodes and every page image and picture crop encodes through them. The
# scalar implementations stay as the accept/reject contract oracle.
set(SIMDUTF_TESTS OFF CACHE BOOL "" FORCE)
set(SIMDUTF_TOOLS OFF CACHE BOOL "" FORCE)
set(SIMDUTF_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(SIMDUTF_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(simdutf
  GIT_REPOSITORY https://github.com/simdutf/simdutf.git
  GIT_TAG v9.2.0
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(simdutf)

# tokenizers-cpp loads a HuggingFace tokenizer.json for the hybrid chunker's
# "hf/1" token counter. It wraps the Rust tokenizers crate behind a small C
# ABI, so the build needs cargo on PATH (the Dockerfiles and the CI runner
# images carry it; a local build needs a Rust toolchain). Pinned to a commit
# because the project publishes no releases. Five patches ride on top:
# hf-only-build drops the sentencepiece and msgpack subdirectories (this
# counter never loads those formats, and sentencepiece vendors its own
# abseil whose absl::* target names collide with the ones gRPC expects from
# its own bundled abseil), and null-on-parse-error keeps a bad tokenizer file
# from taking the server down: upstream unwraps the tokenizer.json parse
# inside an extern "C" fn, the library itself panics on some files, and a panic
# across that boundary aborts the host process, so the patched code returns a
# null handle that FromBlobJSON turns into a null Tokenizer and the caller
# reports as INVALID_ARGUMENT. A third patch, native-aarch64, keeps upstream's
# aarch64 branch from naming a cross toolchain (aarch64-unknown-linux-gnu-gcc)
# when the build host itself is arm64: there the compiler is plain gcc, the
# prefixed name does not exist, and the onig_sys crate's build script fails to
# find any C compiler. The prefixed names are now set only under
# CMAKE_CROSSCOMPILING. A fourth,
# cargo-lock, adds rust/Cargo.lock (upstream ships none) and builds with
# --locked, so the crate graph linked into the server is the reviewed one,
# checksums included, rather than whatever crates.io resolves that day. To
# move it, regenerate the lock with `cargo update` in rust/ and refresh the
# patch. A fifth, null-on-encode-error, does for tokenizers_encode what
# null-on-parse-error does for the load: a file that loads and still cannot
# encode a text (its template names a special token it does not define, say)
# answers null instead of aborting the process. It also names the Rust sources
# as what the library is built from, so that a build directory that holds the
# library already builds it again when a patch changes them.
FetchContent_Declare(tokenizers_cpp
  GIT_REPOSITORY https://github.com/mlc-ai/tokenizers-cpp.git
  GIT_TAG c586c52f93f7b060753bd2388eb96a105cb7374d
  # checkout first so the step is idempotent: FetchContent re-runs the patch
  # step whenever the subbuild re-executes, including on cached trees.
  PATCH_COMMAND git checkout -- CMakeLists.txt rust/src/lib.rs src/huggingface_tokenizer.cc
        COMMAND ${CMAKE_COMMAND} -E rm -f rust/Cargo.lock
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-hf-only-build.patch"
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-null-on-parse-error.patch"
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-native-aarch64.patch"
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-cargo-lock.patch"
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-null-on-encode-error.patch")
FetchContent_MakeAvailable(tokenizers_cpp)
# FetchContent only patches when it populates, so a dependency tree cached
# before the patch existed would keep the panicking load. Fail the configure
# instead, same guard as rapidocr above.
file(READ "${tokenizers_cpp_SOURCE_DIR}/rust/src/lib.rs" GRPARSE_TOKENIZERS_C_SOURCE)
string(FIND "${GRPARSE_TOKENIZERS_C_SOURCE}" "does not load is a null handle" GRPARSE_TOKENIZERS_PATCH_AT)
if(GRPARSE_TOKENIZERS_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "rust/src/lib.rs is unpatched: the tokenizers_cpp source tree predates "
    "patches/tokenizers-cpp-null-on-parse-error.patch. Delete _deps/tokenizers_cpp-* from the "
    "build directory (or the docker build cache) and re-run CMake.")
endif()
string(FIND "${GRPARSE_TOKENIZERS_C_SOURCE}" "cannot be encoded as a null" GRPARSE_TOKENIZERS_PATCH_AT)
if(GRPARSE_TOKENIZERS_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "rust/src/lib.rs is unpatched: the tokenizers_cpp source tree predates "
    "patches/tokenizers-cpp-null-on-encode-error.patch. Delete _deps/tokenizers_cpp-* from the "
    "build directory (or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_TOKENIZERS_C_SOURCE)
file(READ "${tokenizers_cpp_SOURCE_DIR}/CMakeLists.txt" GRPARSE_TOKENIZERS_CMAKE)
string(FIND "${GRPARSE_TOKENIZERS_CMAKE}" "gRParse: hf-only build" GRPARSE_TOKENIZERS_CMAKE_PATCH_AT)
if(GRPARSE_TOKENIZERS_CMAKE_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "tokenizers_cpp CMakeLists.txt is unpatched: the source tree predates "
    "patches/tokenizers-cpp-hf-only-build.patch. Delete _deps/tokenizers_cpp-* from the "
    "build directory (or the docker build cache) and re-run CMake.")
endif()
string(FIND "${GRPARSE_TOKENIZERS_CMAKE}" "gRParse: native aarch64" GRPARSE_TOKENIZERS_AARCH64_PATCH_AT)
if(GRPARSE_TOKENIZERS_AARCH64_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "tokenizers_cpp CMakeLists.txt is unpatched: the source tree predates "
    "patches/tokenizers-cpp-native-aarch64.patch. Delete _deps/tokenizers_cpp-* from the "
    "build directory (or the docker build cache) and re-run CMake.")
endif()
string(FIND "${GRPARSE_TOKENIZERS_CMAKE}" "build --locked" GRPARSE_TOKENIZERS_LOCK_PATCH_AT)
if(GRPARSE_TOKENIZERS_LOCK_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "tokenizers_cpp CMakeLists.txt is unpatched: the source tree predates "
    "patches/tokenizers-cpp-cargo-lock.patch. Delete _deps/tokenizers_cpp-* from the "
    "build directory (or the docker build cache) and re-run CMake.")
endif()
unset(GRPARSE_TOKENIZERS_CMAKE)

# miniz supplies the raw deflate compressor and the CRC-32 the ZIP target
# writes its archives with; the ZIP container itself is written here, because
# no stock archiver produces the byte-identical output a reproducible bundle
# needs.  The release artifact is the amalgamated distribution (two files, no
# build system of its own), so SOURCE_SUBDIR names a directory that does not
# exist: FetchContent then populates without trying to configure it.
FetchContent_Declare(miniz SOURCE_SUBDIR disabled
  URL https://github.com/richgel999/miniz/releases/download/3.1.2/miniz-3.1.2.zip
  URL_HASH SHA256=f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a)
FetchContent_MakeAvailable(miniz)
add_library(miniz STATIC "${miniz_SOURCE_DIR}/miniz.c")
target_include_directories(miniz PUBLIC "${miniz_SOURCE_DIR}")

# OpenCV 5 moved the 2D contour functions RapidOcrOnnx uses (minAreaRect,
# boxPoints, getPerspectiveTransform) out of imgproc into the geometry module.
find_package(OpenCV 5.0 REQUIRED COMPONENTS core imgcodecs imgproc geometry)
find_package(Threads REQUIRED)
# libcurl carries the S3 target's signed PUTs.  The distribution's own, not a
# vendored copy: the three images already ship a TLS stack, and the signing is
# this repo's (Signature V4 over the request headers), so nothing here needs
# an AWS SDK.
find_package(CURL REQUIRED)

# The server links gRPC's vendored BoringSSL statically and libcurl
# dynamically, and libcurl's TLS backend is OpenSSL.  The two define the same
# symbol names, so an executable that exported the static definitions would
# hand libcurl BoringSSL's SSL_* at load time and break it on the first https
# upload.  Keeping every static archive's symbols out of the dynamic symbol
# table is what holds the two apart.
add_library(grparse_curl INTERFACE)
target_link_libraries(grparse_curl INTERFACE CURL::libcurl)
target_link_options(grparse_curl INTERFACE "LINKER:--exclude-libs,ALL")

# The execution-provider hook the patched RapidOcrOnnx nets call into.
# src/inference_model.cpp is the one typed model interface behind it; the
# src/tensorrt/ files listed here hold no TensorRT type (profile choice, the
# engine cache's naming, the OCR profiles, the run lease policy) and build in
# every flavor, and
# cmake/TensorRt.cmake adds the ones that do under GRPARSE_NATIVE_TENSORRT.
add_library(grparse_ort_ep STATIC src/ort_session_ep.cpp src/ocr_shape_buckets.cpp
  src/model_placement.cpp
  src/inference_model.cpp
  src/tensorrt/engine_cache.cpp
  src/tensorrt/ocr_profiles.cpp
  src/tensorrt/onnx_dim_names.cpp
  src/tensorrt/run_leases.cpp
  src/tensorrt/shape_profiles.cpp
  src/targets/sha256.cpp)
target_include_directories(grparse_ort_ep PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/compat")
target_link_libraries(grparse_ort_ep PUBLIC onnxruntime PRIVATE grparse_flags)

file(GLOB RAPIDOCR_SOURCES CONFIGURE_DEPENDS "${rapidocr_SOURCE_DIR}/src/*.cpp")
list(REMOVE_ITEM RAPIDOCR_SOURCES "${rapidocr_SOURCE_DIR}/src/main.cpp")
add_library(rapidocr STATIC ${RAPIDOCR_SOURCES})
target_compile_definitions(rapidocr PRIVATE __CUDA__ UNICODE _UNICODE)
target_include_directories(rapidocr
  PUBLIC
    "${rapidocr_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/compat")
target_link_libraries(rapidocr PUBLIC onnxruntime ${OpenCV_LIBS} grparse_ort_ep)

set(gRPC_INSTALL OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(grpc
  GIT_REPOSITORY https://github.com/grpc/grpc.git
  GIT_TAG v1.84.1
  GIT_SHALLOW TRUE
  GIT_SUBMODULES_RECURSE TRUE)
FetchContent_MakeAvailable(grpc)

# A compiler launcher (the image builds pass ccache) for first-party targets
# only. It is set after the last fetched dependency, so their compile
# commands stay what a seed's /build recorded and ninja keeps their objects;
# the three first-party targets defined above take it explicitly.
set(GRPARSE_COMPILER_LAUNCHER "" CACHE STRING
  "Compiler launcher for gRParse targets, for example ccache")
if(GRPARSE_COMPILER_LAUNCHER)
  set(CMAKE_C_COMPILER_LAUNCHER "${GRPARSE_COMPILER_LAUNCHER}")
  set(CMAKE_CXX_COMPILER_LAUNCHER "${GRPARSE_COMPILER_LAUNCHER}")
  set_target_properties(miniz grparse_ort_ep rapidocr PROPERTIES
    C_COMPILER_LAUNCHER "${GRPARSE_COMPILER_LAUNCHER}"
    CXX_COMPILER_LAUNCHER "${GRPARSE_COMPILER_LAUNCHER}")
endif()
