cmake_minimum_required(VERSION 3.20)
project(gRParse VERSION 0.3.0 LANGUAGES CXX C)

include(CTest)

# C++23: the newest published standard with complete GCC 15 support.
# zxing-cpp 3.x requires at least C++20 in its public headers.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The sources use <print> (absent from GCC 13's libstdc++) and the "{:?}"
# debug format spec (absent before GCC 15's); fail here rather than forty
# minutes into the build.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
  message(FATAL_ERROR
    "gRParse needs GCC 15 or newer (found ${CMAKE_CXX_COMPILER_VERSION}); "
    "build in the image toolchain (Dockerfile.cpu --target deps)")
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Everything links statically into the two binaries; the only shared libraries
# the runtime image stages are ONNX Runtime's (imported below).  Pinned OFF
# because gRPC 1.83.0's CMake flips the default when it is left unset, which
# produced a green build whose server could not load its own libraries.
set(BUILD_SHARED_LIBS OFF)

option(GRPARSE_WERROR "Treat warnings in gRParse code as errors" OFF)
set(GRPARSE_SANITIZE "" CACHE STRING
  "Sanitizers for gRParse targets: address, thread, undefined (comma separated)")

# Applied to first-party targets only; fetched dependencies keep their own flags.
# gRPC pulls its own and abseil's headers in with -I rather than -isystem, so
# any warning they trip is reported against our translation units.  -Wpedantic
# (abseil's __int128), -Wshadow, and deprecation notices therefore stay off or
# non-fatal; everything -Wall/-Wextra covers is an error under GRPARSE_WERROR.
add_library(grparse_flags INTERFACE)
target_compile_options(grparse_flags INTERFACE -Wall -Wextra -Wnon-virtual-dtor)
if(GRPARSE_WERROR)
  target_compile_options(grparse_flags INTERFACE -Werror -Wno-error=deprecated-declarations)
endif()
if(GRPARSE_SANITIZE)
  target_compile_options(grparse_flags INTERFACE
    -fsanitize=${GRPARSE_SANITIZE} -fno-omit-frame-pointer -g)
  target_link_options(grparse_flags INTERFACE -fsanitize=${GRPARSE_SANITIZE})
  # GCC's null, nonnull-attribute and returns-nonnull-attribute checks imply
  # -fno-delete-null-pointer-checks, under which abseil's constexpr
  # function-pointer comparisons are "not a constant expression"; protobuf's
  # MessageDifferencer header instantiates them. Translation units that include
  # that header build without the three checks.
  if(GRPARSE_SANITIZE MATCHES "undefined")
    file(GLOB GRPARSE_DIFFERENCER_SOURCES
      "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    foreach(source IN LISTS GRPARSE_DIFFERENCER_SOURCES)
      file(STRINGS "${source}" uses_differencer REGEX "message_differencer\\.h")
      if(uses_differencer)
        set_source_files_properties("${source}" PROPERTIES COMPILE_OPTIONS
          "-fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute")
      endif()
    endforeach()
  endif()
endif()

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
# because the project publishes no releases. Four patches ride on top:
# hf-only-build drops the sentencepiece and msgpack subdirectories (this
# counter never loads those formats, and sentencepiece vendors its own
# abseil whose absl::* target names collide with the ones gRPC expects from
# its own bundled abseil), and null-on-parse-error keeps a bad tokenizer file
# from taking the server down: upstream unwraps the tokenizer.json parse
# inside an extern "C" fn, and a panic across that boundary aborts the host
# process, so the patched code returns a null handle that FromBlobJSON turns
# into a null Tokenizer and the caller reports as INVALID_ARGUMENT. A third
# patch, native-aarch64, keeps upstream's aarch64 branch from naming a cross
# toolchain (aarch64-unknown-linux-gnu-gcc) when the build host itself is
# arm64: there the compiler is plain gcc, the prefixed name does not exist,
# and the onig_sys crate's build script fails to find any C compiler. The
# prefixed names are now set only under CMAKE_CROSSCOMPILING. A fourth,
# cargo-lock, adds rust/Cargo.lock (upstream ships none) and builds with
# --locked, so the crate graph linked into the server is the reviewed one,
# checksums included, rather than whatever crates.io resolves that day. To
# move it, regenerate the lock with `cargo update` in rust/ and refresh the
# patch.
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
        COMMAND git apply "${CMAKE_CURRENT_SOURCE_DIR}/patches/tokenizers-cpp-cargo-lock.patch")
FetchContent_MakeAvailable(tokenizers_cpp)
# FetchContent only patches when it populates, so a dependency tree cached
# before the patch existed would keep the panicking load. Fail the configure
# instead, same guard as rapidocr above.
file(READ "${tokenizers_cpp_SOURCE_DIR}/rust/src/lib.rs" GRPARSE_TOKENIZERS_C_SOURCE)
string(FIND "${GRPARSE_TOKENIZERS_C_SOURCE}" "std::ptr::null_mut()" GRPARSE_TOKENIZERS_PATCH_AT)
if(GRPARSE_TOKENIZERS_PATCH_AT EQUAL -1)
  message(FATAL_ERROR "rust/src/lib.rs is unpatched: the tokenizers_cpp source tree predates "
    "patches/tokenizers-cpp-null-on-parse-error.patch. Delete _deps/tokenizers_cpp-* from the "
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

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(STAGED_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/proto")
file(MAKE_DIRECTORY "${GENERATED_DIR}")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/document/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/office/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/email/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/lolhtml/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/fastwarc/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/calamine/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1")
configure_file(document.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/document/v1/document.proto" COPYONLY)
configure_file(parse_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_types.proto" COPYONLY)
configure_file(parse.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse.proto" COPYONLY)
configure_file(parse_stream.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_stream.proto" COPYONLY)
configure_file(office_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/office/v1/office_service.proto" COPYONLY)
# The collector wire contracts, vendored byte-identical from their repos
# (collectors/README.md). epub_types.proto stages under its import path name.
configure_file(collectors/asr_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1/asr_service.proto" COPYONLY)
configure_file(collectors/email_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/email/v1/email_service.proto" COPYONLY)
configure_file(collectors/xml.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml.proto" COPYONLY)
configure_file(collectors/xml_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml_service.proto" COPYONLY)
configure_file(collectors/unlimited_ocr.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.proto" COPYONLY)
configure_file(collectors/ebcdic.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic.proto" COPYONLY)
configure_file(collectors/ebcdic_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.proto" COPYONLY)
configure_file(collectors/epub_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/types.proto" COPYONLY)
configure_file(collectors/epub_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/epub_service.proto" COPYONLY)
configure_file(collectors/markup.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup.proto" COPYONLY)
configure_file(collectors/markup_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup_service.proto" COPYONLY)
configure_file(collectors/lolhtml_types.proto
  "${STAGED_PROTO_DIR}/lolhtml/v1/types.proto" COPYONLY)
configure_file(collectors/lolhtml_service.proto
  "${STAGED_PROTO_DIR}/lolhtml/v1/lolhtml_service.proto" COPYONLY)
configure_file(collectors/warc.proto
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc.proto" COPYONLY)
configure_file(collectors/warc_service.proto
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc_service.proto" COPYONLY)
# pdf_types.proto stages under its import path name, like epub_types.proto.
configure_file(collectors/pdf_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/types.proto" COPYONLY)
configure_file(collectors/pdf_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/pdf_service.proto" COPYONLY)
# calamine_types.proto stages under its import path name, like
# epub_types.proto; the calamine package is calamine.v1, not ai.pipestream.*.
configure_file(collectors/calamine_types.proto
  "${STAGED_PROTO_DIR}/calamine/v1/types.proto" COPYONLY)
configure_file(collectors/calamine_service.proto
  "${STAGED_PROTO_DIR}/calamine/v1/calamine_service.proto" COPYONLY)
# The PdfBackendService contract (backends/README.md; canonical home is the
# parser-protos repo), staged under the package import path.
configure_file(backends/pdf_backend_types.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.proto" COPYONLY)
configure_file(backends/pdf_backend_service.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.proto" COPYONLY)
# The OpenNLP analysis document Document.analyses carries verbatim, vendored
# from the opennlp-sandbox gRPC API (collectors/README.md).
configure_file(collectors/opennlp_document.proto
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.proto" COPYONLY)
configure_file(collectors/opennlp_annotations.proto
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.proto" COPYONLY)

set(DOCUMENT_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/document/v1/document.proto")
set(PARSE_TYPES_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_types.proto")
set(PARSE_SERVICE_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse.proto")
set(PARSE_STREAM_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_stream.proto")
set(OFFICE_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/office/v1/office_service.proto")
set(COLLECTOR_PROTOS
  "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1/asr_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/email/v1/email_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/types.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/epub_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup_service.proto"
  "${STAGED_PROTO_DIR}/lolhtml/v1/types.proto"
  "${STAGED_PROTO_DIR}/lolhtml/v1/lolhtml_service.proto"
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc.proto"
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/types.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/pdf_service.proto"
  "${STAGED_PROTO_DIR}/calamine/v1/types.proto"
  "${STAGED_PROTO_DIR}/calamine/v1/calamine_service.proto"
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.proto"
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.proto"
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.proto"
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.proto")
set(COLLECTOR_GENERATED
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.h"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
  "${GENERATED_DIR}/calamine/v1/types.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.pb.h"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.h"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.h")
add_custom_command(
  OUTPUT "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.h"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.h"
         ${COLLECTOR_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${DOCUMENT_PROTO} ${PARSE_TYPES_PROTO} ${PARSE_SERVICE_PROTO} ${PARSE_STREAM_PROTO}
       ${OFFICE_PROTO} ${COLLECTOR_PROTOS}
  DEPENDS document.proto parse_types.proto parse.proto parse_stream.proto office_service.proto
          collectors/asr_service.proto collectors/email_service.proto
          collectors/xml.proto collectors/xml_service.proto
          collectors/unlimited_ocr.proto
          collectors/ebcdic.proto collectors/ebcdic_service.proto
          collectors/epub_types.proto collectors/epub_service.proto
          collectors/markup.proto collectors/markup_service.proto
          collectors/lolhtml_types.proto collectors/lolhtml_service.proto
          collectors/warc.proto collectors/warc_service.proto
          collectors/pdf_types.proto collectors/pdf_service.proto
          collectors/calamine_types.proto collectors/calamine_service.proto
          backends/pdf_backend_types.proto backends/pdf_backend_service.proto
          collectors/opennlp_document.proto collectors/opennlp_annotations.proto
          protoc grpc_cpp_plugin
  VERBATIM)
# STATIC explicitly, same reason as grparse_core below.
# google.rpc.Status, the gRPC rich-error envelope. A rejection carries its
# typed detail (OptionRejection) packed in Status.details, the encoding every
# gRPC client library decodes; the schema comes from grpc's own googleapis.
set(RPC_STATUS_PROTO_ROOT "${grpc_SOURCE_DIR}/third_party/googleapis")
add_custom_command(
  OUTPUT "${GENERATED_DIR}/google/rpc/status.pb.cc"
         "${GENERATED_DIR}/google/rpc/status.pb.h"
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${RPC_STATUS_PROTO_ROOT}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       ${RPC_STATUS_PROTO_ROOT}/google/rpc/status.proto
  DEPENDS ${RPC_STATUS_PROTO_ROOT}/google/rpc/status.proto protoc
  VERBATIM)
add_library(grparse_proto STATIC
  "${GENERATED_DIR}/google/rpc/status.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.cc")
target_include_directories(grparse_proto PUBLIC "${GENERATED_DIR}")
target_link_libraries(grparse_proto PUBLIC grpc++)
# Generated messages add PROTOBUF_TSAN_DECLARE_MEMBER only in TUs compiled
# with ThreadSanitizer. Leaving this library unsanitized while first-party
# code is instrumented makes every inline accessor see a different Impl_
# layout, which corrupts string fields under TSan.
if(GRPARSE_SANITIZE)
  target_compile_options(grparse_proto PRIVATE
    -fsanitize=${GRPARSE_SANITIZE} -fno-omit-frame-pointer -g)
endif()

# STATIC explicitly: a dependency's CMake can flip the ambient
# BUILD_SHARED_LIBS default, and a shared grparse_core would be invisible to
# the Dockerfile's runtime-closure staging (its ldd pass runs without the
# build tree mounted).  gRPC 1.83.0 did exactly that: green build, image
# whose server could not load libgrparse_core.so.
add_library(grparse_core STATIC
  src/barcode_decoder.cpp
  src/base64.cpp
  src/call_executor.cpp
  src/collector_coordinator.cpp
  src/confluence_storage.cpp
  src/confluence_storage_format.cpp
  src/confluence/storage_blocks.cpp
  src/confluence/storage_fold.cpp
  src/confluence/storage_node.cpp
  src/confluence/storage_parser.cpp
  src/confluence/storage_table.cpp
  src/confluence/storage_text.cpp
  src/docling_map.cpp
  src/office_fold/anchor_index.cpp
  src/office_fold/annotation_fold.cpp
  src/office_fold/arena.cpp
  src/office_fold/attachments.cpp
  src/office_fold/chart_fold.cpp
  src/office_fold/fold_base.cpp
  src/office_fold/form_fold.cpp
  src/office_fold/grid_cells.cpp
  src/office_fold/integrity_check.cpp
  src/office_fold/object_fold.cpp
  src/office_fold/page_fold.cpp
  src/office_fold/run_text.cpp
  src/office_fold/shape_fold.cpp
  src/office_fold/shape_meta.cpp
  src/office_fold/sheet_fold.cpp
  src/office_fold/sheet_header_band.cpp
  src/office_fold/value_convert.cpp
  src/office_fold/writer_fold.cpp
  src/document_merge.cpp
  src/workbook_cells.cpp
  src/json_reader.cpp
  src/structured_data.cpp
  src/image_ref.cpp
  src/warning.cpp
  src/document_repair.cpp
  src/structure_repair.cpp
  src/epub_book.cpp
  src/document_render.cpp
  src/render/renderer_base.cpp
  src/render/json_key_order.cpp
  src/render/load_normalization.cpp
  src/render/display_width.cpp
  src/render/markdown_text.cpp
  src/render/text_class.cpp
  src/render/value_repr.cpp
  src/render/meta_repr.cpp
  src/render/table_markdown.cpp
  src/render/canonical_json_writer.cpp
  src/render/canonical_json_labels.cpp
  src/render/canonical_json_renderer.cpp
  src/render/markdown_walk.cpp
  src/render/markdown_renderer.cpp
  src/render/html_renderer.cpp
  src/render/gdocs_renderer.cpp
  src/render/doctags_renderer.cpp
  src/render/doclang_renderer.cpp
  src/render/doclang_track.cpp
  src/render/dclx_renderer.cpp
  src/render/picture_image.cpp
  src/render/vtt_renderer.cpp
  src/render/latex_renderer.cpp
  src/chunking/token_counter.cpp
  src/chunking/sentence_rules.cpp
  src/chunking/heading_content.cpp
  src/chunking/chunker.cpp
  src/collectors/asr_audio_fold.cpp
  src/collectors/asr_collector.cpp
  src/collectors/calamine_collector.cpp
  src/collectors/collector_support.cpp
  src/collectors/ebcdic_collector.cpp
  src/collectors/unlimited_ocr_collector.cpp
  src/collectors/email_collector.cpp
  src/collectors/epub_collector.cpp
  src/collectors/fastwarc_collector.cpp
  src/collectors/lol_html_collector.cpp
  src/collectors/markup_collector.cpp
  src/collectors/pdf_collector.cpp
  src/collectors/xml_collector.cpp
  src/collector_endpoints.cpp
  src/parse_support.cpp
  src/input_format.cpp
  src/gzip_head.cpp
  src/mediawiki_input.cpp
  src/source_parse.cpp
  src/conversion_outputs.cpp
  src/task_registry.cpp
  src/vlm_custom_options.cpp
  src/preset_options.cpp
  src/form_field_keying.cpp
  src/asr_preset.cpp
  src/selector_types.cpp
  src/embedding_model_validation.cpp
  src/table_cell_offsets.cpp
  src/table_grid_shape.cpp
  src/track_validation.cpp
  src/iwork/cell_format.cpp
  src/iwork/iwa_stream.cpp
  src/iwork/iwa_tables.cpp
  src/iwork/legacy_tables.cpp
  src/iwork/iwork_tables.cpp
  src/option_rejection.cpp
  src/model_pass_report.cpp
  src/service_health.cpp
  src/service_identity.cpp
  src/structure_validation.cpp
  src/document_parser_service.cpp
  src/document_streaming_service.cpp
  src/streaming/document_stream_cv.cpp
  src/streaming/document_stream_finish.cpp
  src/streaming/document_stream_legs.cpp
  src/streaming/document_stream_pdf_route.cpp
  src/streaming/document_stream_plan.cpp
  src/streaming/document_stream_post.cpp
  src/streaming/document_stream_reactor.cpp
  src/streaming/document_stream_upload.cpp
  src/streaming/source_stream_reactor.cpp
  src/streaming/stream_support.cpp
  src/office_collector.cpp
  src/document_passwords.cpp
  src/office_cv_enrichment.cpp
  src/figure_classifier.cpp
  src/document_assembly.cpp
  src/assembly_floats.cpp
  src/line_joiner.cpp
  src/list_marker.cpp
  src/assembly_blocks.cpp
  src/assembly_headings.cpp
  src/assembly_table_data.cpp
  src/confidence.cpp
  src/in_memory_document.cpp
  src/consensus_page_source.cpp
  src/remote_page_source.cpp
  src/raster_adopt.cpp
  src/pdf_page_frame.cpp
  src/pdf_form_widgets.cpp
  src/pdf_catalog.cpp
  src/pdf_backend_trailer.cpp
  src/ocr_engine.cpp
  src/ocr_lone_glyph.cpp
  src/check_box_mark.cpp
  src/unmapped_characters.cpp
  src/layout_decode.cpp
  src/layout_engine.cpp
  src/code_formula_crops.cpp
  src/ocr_image_regions.cpp
  src/ocr_rect_render.cpp
  src/page_previews.cpp
  src/page_source_watch.cpp
  src/page_projection.cpp
  src/stream_delta.cpp
  src/host_memory_gate.cpp
  src/page_layer_route.cpp
  src/page_scheduler.cpp
  src/prometheus_metrics.cpp
  src/placement_metrics.cpp
  src/reading_order.cpp
  src/region_geometry.cpp
  src/pdf_printed_rules.cpp
  src/printed_rules.cpp
  src/ruled_table.cpp
  src/ruled_table_guards.cpp
  src/ruled_table_lattice.cpp
  src/table_column_anchor.cpp
  src/table_structure.cpp
  src/table_structure_engine.cpp
  src/targets/bundle.cpp
  src/targets/s3_client.cpp
  src/targets/s3_uploader.cpp
  src/targets/sigv4.cpp
  src/targets/target_step.cpp
  src/targets/zip_writer.cpp
  src/text_geometry.cpp
  src/document_geometry.cpp
  src/document_reading_order.cpp
  src/heading_hierarchy.cpp
  src/heading_numbering_lexicon.cpp
  src/paragraph_split.cpp)
target_include_directories(grparse_core PUBLIC include)
# The served version string is "grparse-<version>-<flavor>": the version is
# the project() line at the top of this file (the one place a release bumps,
# docs/RELEASING.md) and the flavor names the accelerator this build carries.
# PUBLIC so the contract test asserts the exact string the server serves;
# both change once per release or per flavor, so they never bust ccache.
target_compile_definitions(grparse_core
  PUBLIC GRPARSE_VERSION="${PROJECT_VERSION}"
         GRPARSE_ORT_PACKAGE_NAME="${GRPARSE_ORT_PACKAGE}")
# The parse identity's build field (Document.parse.build): SHA-256 over the
# path and SHA-256 of every file that can change what a parse produces, so
# two builds that carry the same unbumped version still tell apart. Taken
# when CMake configures, which every image build does from scratch; a dev
# tree that edits sources without reconfiguring keeps its old digest.
# The digest changes on every commit, so it is a define of one translation
# unit (src/service_identity.cpp, read through grparse::source_digest()) and
# never of the target: on the command line of every object it made each
# commit miss ccache on all of grparse_core and every test (#239).
include(cmake/SourceDigest.cmake)
grparse_source_digest(GRPARSE_SOURCE_DIGEST "${CMAKE_CURRENT_SOURCE_DIR}")
set_source_files_properties(src/service_identity.cpp PROPERTIES
  COMPILE_DEFINITIONS "GRPARSE_SOURCE_DIGEST=\"${GRPARSE_SOURCE_DIGEST}\"")
target_link_libraries(grparse_core
  # grparse_curl is PUBLIC for its link options alone: they belong to every
  # executable that ends up with both TLS stacks in its link closure.
  PUBLIC grparse_proto rapidocr Threads::Threads grparse_curl
  PRIVATE ZXing::ZXing yaml-cpp::yaml-cpp simdutf::simdutf miniz tokenizers_cpp grparse_flags)

add_executable(grparse-server src/main.cpp src/server_config.cpp)
target_link_libraries(grparse-server PRIVATE grparse_core grparse_flags grpc++_reflection)

add_executable(grparse-stream-client src/stream_pdf_client.cpp)
target_link_libraries(grparse-stream-client PRIVATE grparse_proto grparse_flags)

if(BUILD_TESTING)
  set(GRPARSE_TESTS
    barcode-decoder-test
    base64-test
    call-executor-test
    canonical-json-test
    chunking-test
    chunk-hf-tokenizer-test
    chunk-hf-model-test
    collector-coordinator-test
    confidence-test
    confluence-storage-test
    docling-map-test
    document-assembly-test
    assembly-floats-test
    convert-options-test
    vlm-custom-options-test
    preset-enums-test
    selector-enums-test
    slim-2155-options-test
    form-field-keying-test
    asr-preset-test
    table-cell-offsets-test
    table-grid-shape-test
    track-schema-112-test
    track-schema-113-test
    webvtt-parity-test
    dclx-archive-parity-test
    iwork-cell-values-test
    renderer-parity-518-test
    engine-model-config-wire-test
    docling-parity-golden-test
    document-collectors-test
    unlimited-ocr-test
    document-merge-test
    document-render-test
    document-repair-test
    structure-rules-test
    structure-repair-test
    arena-ref-test
    epub-book-test
    figure-classifier-test
    gdocs-renderer-test
    layout-decode-test
    layout-engine-test
    office-collector-test
    office-fallback-test
    image-bytes-e2e-test
    office-cv-enrichment-test
    office-page-memory-test
    ocr-shape-buckets-test
    ort-session-ep-test
    inference-model-test
    tensorrt-profiles-test
    tensorrt-engine-cache-test
    tensorrt-run-leases-test
    onnx-dim-names-test
    code-formula-crops-test
    ocr-image-regions-test
    ocr-rect-render-test
    page-previews-test
    time-limits-test
    page-projection-test
    stream-delta-test
    host-memory-gate-test
    page-scheduler-test
    pdf-source-test
    remote-pdf-source-test
    raster-adopt-test
    consensus-page-source-test
    prometheus-metrics-test
    raster-source-test
    reading-order-test
    ocr-lone-glyph-test
    check-box-mark-test
    unmapped-characters-test
    page-layer-route-test
    pdf-source-unmapped-test
    assembly-blocks-test
    region-geometry-test
    resource-pool-test
    streaming-service-test
    table-structure-engine-test
    table-structure-test
    table-column-anchor-test
    ruled-table-test
    ruled-table-pass-test
    pdf-printed-rules-test
    targets-test
    text-geometry-test
    warc-stub-wire-test
    document-reading-order-test
    heading-hierarchy-test
    heading-numbering-keywords-test
    asr-keep-media-test
    asr-mlx-audio-test
    asr-audio-analysis-test
    list-marker-test
    input-format-test
    unparsed-input-test
    paragraph-split-test
    service-identity-test
    service-health-test
    ocr-box-rescue-test)
  foreach(test_name IN LISTS GRPARSE_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  # docling-serve 16713d5 EngineModelConfig, compiled beside gRParse's so the
  # wire test can compare tag to type and round-trip the bytes.
  set(SERVE_ENGINE_DIR "${CMAKE_CURRENT_BINARY_DIR}/serve_engine_model")
  file(MAKE_DIRECTORY "${SERVE_ENGINE_DIR}")
  add_custom_command(
    OUTPUT "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.cc"
           "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${SERVE_ENGINE_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/docling_serve_engine_model.proto
    DEPENDS tests/fixtures/docling_serve_engine_model.proto protoc
    VERBATIM)
  add_library(grparse_serve_engine_fixture STATIC
    "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.cc")
  target_include_directories(grparse_serve_engine_fixture PUBLIC "${SERVE_ENGINE_DIR}")
  target_link_libraries(grparse_serve_engine_fixture PUBLIC grparse_proto)
  target_link_libraries(engine-model-config-wire-test PRIVATE grparse_serve_engine_fixture)
  target_include_directories(engine-model-config-wire-test PRIVATE "${SERVE_ENGINE_DIR}")
  # The identity test compares source_digest() with the configure-time value
  # under another name, so GRPARSE_SOURCE_DIGEST stays on one command line.
  set_source_files_properties(tests/service_identity_test.cpp PROPERTIES
    COMPILE_DEFINITIONS "GRPARSE_STAMPED_DIGEST=\"${GRPARSE_SOURCE_DIGEST}\"")
  # The digest function itself, over scratch trees: stable for one tree,
  # moved by any identity source (cmake/SourceDigest.cmake, #239).
  add_test(NAME source-digest-script
    COMMAND ${CMAKE_COMMAND} -DGRPARSE_SOURCE_ROOT=${CMAKE_SOURCE_DIR}
      -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/source-digest-test
      -P ${CMAKE_SOURCE_DIR}/tests/source_digest_test.cmake)
  set_tests_properties(source-digest-script PROPERTIES TIMEOUT 60 LABELS grparse)
  # The YAML export test loads its output back to check the scalar tags.
  target_link_libraries(document-render-test PRIVATE yaml-cpp::yaml-cpp)
  target_link_libraries(iwork-cell-values-test PRIVATE miniz)
  # The unparsed-input cases gzip their MediaWiki exports with miniz.
  target_link_libraries(unparsed-input-test PRIVATE miniz)
  # The image builds stage the runtime library closure with
  # scripts/stage-runtime-closure.sh (the runtime bases carry nothing but
  # glibc). Its own check runs with the suite, so a build stage whose ldd
  # walk would ship an incomplete closure fails at ctest, before staging.
  add_test(NAME stage-runtime-closure-script
    COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test/stage-runtime-closure-test.sh)
  set_tests_properties(stage-runtime-closure-script PROPERTIES TIMEOUT 120 LABELS grparse)
  # The CUDA GPU placement receipt (scripts/test/gpu-placement-cuda-test.sh,
  # stack suite gpu-placement-cuda) run against a fake docker: its own checks
  # are tested in every build, where there is no GPU.
  add_test(NAME gpu-placement-cuda-script
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/gpu-placement-cuda-selftest.sh)
  set_tests_properties(gpu-placement-cuda-script PROPERTIES TIMEOUT 300 LABELS grparse)
  # Every service of compose.stack.yaml restarts after a crash or a reboot,
  # and the one-shot model loader does not (scripts/test/stack-restart-policy-test.sh).
  add_test(NAME stack-restart-policy
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-restart-policy-test.sh)
  set_tests_properties(stack-restart-policy PROPERTIES TIMEOUT 60 LABELS grparse)
  # compose.stack.embeddings.yaml requires a named embedding backend (#395,
  # scripts/test/stack-embeddings-backend-test.sh).
  add_test(NAME stack-embeddings-backend
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-embeddings-backend-test.sh)
  set_tests_properties(stack-embeddings-backend PROPERTIES TIMEOUT 60 LABELS grparse)
  # grpc-asr asks for the same device as gRParse in the CUDA, cpu and
  # openvino variants of the stack (scripts/test/stack-asr-device-test.sh).
  add_test(NAME stack-asr-device
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-asr-device-test.sh)
  set_tests_properties(stack-asr-device PROPERTIES TIMEOUT 60 LABELS grparse)
  # The checker every image build runs after ctest, over synthetic JUnit
  # files: a skip outside the allowed tiers fails it (scripts/check-skips.sh).
  add_test(NAME check-skips-script
    COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test/check-skips-test.sh)
  set_tests_properties(check-skips-script PROPERTIES TIMEOUT 60 LABELS grparse)
  # Opt-in oracle battery (eval/README.md): skips (77) unless GRPARSE_TARGET,
  # VLM_ENDPOINT and EVAL_CORPUS are set in the environment, so a green
  # build never claims it ran.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME vlm-oracle-eval
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/eval/compare_vlm.py)
    set_tests_properties(vlm-oracle-eval PROPERTIES SKIP_RETURN_CODE 77 LABELS eval)
    # Structural scorecard (eval/README.md): scores a running gRParse at
    # GRPARSE_TARGET against eval/scorecard/baseline; skips (77) when the
    # service is unreachable or grpcio is absent, fails (1) on a regression.
    add_test(NAME structural-scorecard
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/eval/scorecard/run.py
      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(structural-scorecard PROPERTIES SKIP_RETURN_CODE 77 LABELS eval)
  endif()
  # Development utility for the canonical JSON validation harness
  # (scripts/validate_canonical_json.py): Document in, canonical JSON out.
  # Built with the tests, never installed or staged into images.
  add_executable(grparse-canonical-json-tool tests/canonical_json_tool.cpp)
  target_link_libraries(grparse-canonical-json-tool PRIVATE grparse_core grparse_flags)
  # Development utility for the Markdown validation harness
  # (scripts/validate_markdown.py): Document in, Markdown out.  Built with the
  # tests, never installed or staged into images.
  add_executable(grparse-markdown-tool tests/markdown_tool.cpp)
  target_link_libraries(grparse-markdown-tool PRIVATE grparse_core grparse_flags)
  # Development utility for layout measurement: a document in, per-page
  # detections, label counts, and device timings out on whichever execution
  # provider the environment selects.  Built with the tests, never installed
  # or staged into images.
  add_executable(grparse-layout-tool tests/layout_tool.cpp)
  target_include_directories(grparse-layout-tool PRIVATE compat)
  target_link_libraries(grparse-layout-tool PRIVATE grparse_core grparse_ort_ep grparse_flags)
  # The umbrella target is what image builds compile.  Building it (instead of
  # naming test binaries in each Dockerfile) means a test added here can never
  # be silently absent from an image's ctest run ("Not Run" failures).
  add_custom_target(grparse-tests DEPENDS ${GRPARSE_TESTS})
  # The scheduler and streaming tests exercise multi-worker paths; keep their
  # ceiling well above the ~1s they need so a stall fails instead of hanging CI.
  # The label keeps `ctest -L grparse` clear of tests registered by fetched
  # dependencies (re2 registers ~20 of its own).  The ceiling is a cache
  # variable because emulated multi-arch image builds (arm64 under QEMU) run
  # the same suite one to two orders of magnitude slower than native.
  set(GRPARSE_TEST_TIMEOUT 120 CACHE STRING
    "Per-test ctest timeout in seconds for the grparse suite")
  set_tests_properties(${GRPARSE_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  set_tests_properties(docling-parity-golden-test PROPERTIES
    ENVIRONMENT "GRPARSE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}")
  # The layout golden needs the real model file; without it the test skips
  # (exit 77) so environments that never download models stay green while any
  # environment with models proves the decode against the reference output.
  # GRPARSE_TEST_REQUIRE_MODELS=1 in the environment turns that skip into a
  # failure; the CI cpu-image job provides the models and sets it.
  set_tests_properties(figure-classifier-test layout-engine-test table-structure-engine-test PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT
      "GRPARSE_TEST_MODELS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/models;GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  # Same gate for the hf/1 chunk tokenizer's real-model tier: the fixture
  # tier (chunk-hf-tokenizer-test) always runs against the tiny committed
  # tokenizer.json; the model tier skips without a deployment's
  # models/chunk/tokenizer.json.
  set_tests_properties(chunk-hf-model-test PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT
      "GRPARSE_TEST_MODELS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/models;GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  set_tests_properties(chunk-hf-tokenizer-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  # ZXing is compiled in, so the barcode tests never skip; they only need the
  # committed QR fixture.  The scheduler test loads the same fixture to prove
  # the class-triggered decode end to end, and the office enrichment test
  # runs it through a fake detector to prove the hybrid leg without models.
  set_tests_properties(barcode-decoder-test page-scheduler-test office-cv-enrichment-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
endif()

install(TARGETS grparse-server grparse-stream-client RUNTIME DESTINATION bin)

# ---- data plane: content sniffing and data-change counters ------------------
# Appended as one block: the sources join grparse_core and the tests join the
# grparse suite with the same timeout and label as the list above. The
# sniffer test reads the scorecard corpus when it is present, so a signature
# the synthetic cases model wrongly fails against the real fixtures.
target_sources(grparse_core PRIVATE
  src/content_sniff.cpp
  src/data_totals.cpp)
if(BUILD_TESTING)
  set(GRPARSE_DATA_TESTS content-sniff-test unary-response-cap-test)
  foreach(test_name IN LISTS GRPARSE_DATA_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_DATA_TESTS})
  set_tests_properties(${GRPARSE_DATA_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # The fuzz regressions tier replays the inputs the fuzzers found
  # (fuzz/regressions/), under the fuzzers' heap budget.
  set_tests_properties(content-sniff-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_CORPUS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/corpus;GRPARSE_FUZZ_REGRESSIONS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions")
  # The response cap's setting lives in the server's own source, not the
  # library, like the rest of the startup configuration.
  target_sources(unary-response-cap-test PRIVATE src/server_config.cpp)
  target_include_directories(unary-response-cap-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
endif()

# ---- anti-drift battery: determinism, idempotence, data contracts ----------
# Appended as one block, like the data plane above: these tests own no
# sources of their own, they pin what the modules already built must keep
# producing. Split by module so no single file grows into a catch-all.
if(BUILD_TESTING)
  set(GRPARSE_DRIFT_TESTS
    assembly-determinism-test
    geometry-order-determinism-test
    repair-idempotence-test
    data-contract-map-test
    data-contract-origin-test)
  foreach(test_name IN LISTS GRPARSE_DRIFT_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_DRIFT_TESTS})
  set_tests_properties(${GRPARSE_DRIFT_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- chart derender leg: grpc-enrich contract, module, and chart tests ------
# Appended as one block. The enrich contract is vendored like every collector
# contract (collectors/README.md) and compiled by its own protoc step so the
# staged document.proto it imports is the one generated above; the stubs join
# grparse_proto, the leg joins grparse_core, and the tests join the grparse
# suite with the same timeout and label as the list above.
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/enrich/v1")
configure_file(collectors/enrich_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/enrich/v1/enrich_service.proto" COPYONLY)
set(ENRICH_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/enrich/v1/enrich_service.proto")
set(ENRICH_GENERATED
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.grpc.pb.h")
add_custom_command(
  OUTPUT ${ENRICH_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${ENRICH_PROTO}
  DEPENDS collectors/enrich_service.proto document.proto
          "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
          protoc grpc_cpp_plugin
  VERBATIM)
target_sources(grparse_proto PRIVATE
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/enrich/v1/enrich_service.grpc.pb.cc")
target_sources(grparse_core PRIVATE src/chart_derender.cpp src/enrich_failures.cpp
  src/chart_extraction_policy.cpp
  src/ocr_preset_policy.cpp)
if(BUILD_TESTING)
  set(GRPARSE_CHART_TESTS chart-composite-test chart-derender-test chart-extraction-policy-test
    enrich-failures-test chart-outputs-e2e-test ocr-preset-policy-test)
  foreach(test_name IN LISTS GRPARSE_CHART_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_CHART_TESTS})
  set_tests_properties(${GRPARSE_CHART_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # Needs a running grpc-enrich and a chart PNG; skips without them.
  set_tests_properties(chart-outputs-e2e-test PROPERTIES SKIP_RETURN_CODE 77)
endif()

# ---- Storage connectors: Azure Blob, Google Cloud Storage, Google Drive ----
# and connector plugins behind Source and Target (src/storage/connectors.h).
# storage_wire.proto holds the typed shapes of the JSON those services speak
# (token replies, JWT header and claims, object listings); it is internal and
# compiled by its own protoc step into its own include directory. RS256 for
# the Google service account grant uses gRPC's BoringSSL (target crypto), the
# same TLS stack the server already links.
set(STORAGE_WIRE_DIR "${CMAKE_CURRENT_BINARY_DIR}/storage_wire")
file(MAKE_DIRECTORY "${STORAGE_WIRE_DIR}")
add_custom_command(
  OUTPUT "${STORAGE_WIRE_DIR}/storage_wire.pb.cc" "${STORAGE_WIRE_DIR}/storage_wire.pb.h"
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/src/storage
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${STORAGE_WIRE_DIR}
       ${CMAKE_CURRENT_SOURCE_DIR}/src/storage/storage_wire.proto
  DEPENDS src/storage/storage_wire.proto protoc
  VERBATIM)
target_sources(grparse_core PRIVATE
  "${STORAGE_WIRE_DIR}/storage_wire.pb.cc"
  src/storage/azure_blob.cpp
  src/storage/connectors.cpp
  src/storage/google_auth.cpp
  src/storage/google_storage.cpp
  src/storage/http_call.cpp
  src/storage/object_store.cpp
  src/storage/remote_sources.cpp)
target_include_directories(grparse_core PRIVATE "${STORAGE_WIRE_DIR}")
target_link_libraries(grparse_core PRIVATE crypto)
if(BUILD_TESTING)
  # The fixture plugin's typed config, a test-only contract.
  set(STORAGE_FIXTURE_DIR "${CMAKE_CURRENT_BINARY_DIR}/storage_fixture")
  file(MAKE_DIRECTORY "${STORAGE_FIXTURE_DIR}")
  add_custom_command(
    OUTPUT "${STORAGE_FIXTURE_DIR}/storage_plugin_fixture.pb.cc"
           "${STORAGE_FIXTURE_DIR}/storage_plugin_fixture.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/support
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${STORAGE_FIXTURE_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/storage_plugin_fixture.proto
    DEPENDS tests/support/storage_plugin_fixture.proto protoc
    VERBATIM)
  add_library(grparse_storage_fixture STATIC "${STORAGE_FIXTURE_DIR}/storage_plugin_fixture.pb.cc")
  target_include_directories(grparse_storage_fixture PUBLIC "${STORAGE_FIXTURE_DIR}")
  target_link_libraries(grparse_storage_fixture PUBLIC grparse_proto)
  set(GRPARSE_STORAGE_TESTS storage-connectors-test storage-connectors-e2e-test
      remote-sources-test remote-sources-e2e-test)
  foreach(test_name IN LISTS GRPARSE_STORAGE_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_include_directories(${test_name} PRIVATE "${STORAGE_WIRE_DIR}" tests)
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_storage_fixture grparse_flags crypto)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_STORAGE_TESTS})
  set_tests_properties(${GRPARSE_STORAGE_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # Needs the emulators scripts/test/storage-connectors-e2e-test.sh starts.
  set_tests_properties(storage-connectors-e2e-test PROPERTIES SKIP_RETURN_CODE 77)
  # Needs RustFS and the HTTP servers scripts/test/remote-sources-e2e-test.sh starts.
  set_tests_properties(remote-sources-e2e-test PROPERTIES SKIP_RETURN_CODE 77)
endif()

# ---- VLM convert leg: grpc-vlm-convert contract, module, and tests ----------
# Appended as one block, mirroring the enrich chart derender leg. The contract
# is vendored under collectors/ and compiled by its own protoc step; the stubs
# join grparse_proto, the leg joins grparse_core, and the tests join the suite.
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/vlm/v1")
configure_file(collectors/vlm_convert.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/vlm/v1/vlm_convert.proto" COPYONLY)
set(VLM_CONVERT_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/vlm/v1/vlm_convert.proto")
set(VLM_CONVERT_GENERATED
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.pb.h"
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h")
add_custom_command(
  OUTPUT ${VLM_CONVERT_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${VLM_CONVERT_PROTO}
  DEPENDS collectors/vlm_convert.proto document.proto
          "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
          protoc grpc_cpp_plugin
  VERBATIM)
target_sources(grparse_proto PRIVATE
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/vlm/v1/vlm_convert.grpc.pb.cc")
target_sources(grparse_core PRIVATE src/vlm_convert.cpp)
if(BUILD_TESTING)
  set(GRPARSE_VLM_TESTS vlm-convert-test vlm-page-order-test)
  foreach(test_name IN LISTS GRPARSE_VLM_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_VLM_TESTS})
  set_tests_properties(${GRPARSE_VLM_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- LightOnOCR leg: grpc-lighton-ocr contract, collector, and tests ---------
# Appended as one block, mirroring the VLM convert leg above. The contract is
# vendored under collectors/ (its document.proto is this repo's, pinned in
# collectors/PINS.tsv) and compiled by its own protoc step; the stubs join
# grparse_proto, the collector joins grparse_core, and the test joins the
# suite.
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/lightonocr/v1")
configure_file(collectors/lighton_ocr.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.proto" COPYONLY)
set(LIGHTON_OCR_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.proto")
set(LIGHTON_OCR_GENERATED
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.pb.h"
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.grpc.pb.h")
add_custom_command(
  OUTPUT ${LIGHTON_OCR_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${LIGHTON_OCR_PROTO}
  DEPENDS collectors/lighton_ocr.proto document.proto
          "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
          protoc grpc_cpp_plugin
  VERBATIM)
target_sources(grparse_proto PRIVATE
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/lightonocr/v1/lighton_ocr.grpc.pb.cc")
target_sources(grparse_core PRIVATE src/collectors/lighton_collector.cpp)
if(BUILD_TESTING)
  set(GRPARSE_LIGHTON_TESTS lighton-ocr-test)
  foreach(test_name IN LISTS GRPARSE_LIGHTON_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_LIGHTON_TESTS})
  set_tests_properties(${GRPARSE_LIGHTON_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- orientation recovery: turned scans re-read upright -----------------------
# Appended as one block, like the data plane above: the source joins
# grparse_core and the test joins the grparse suite with the same timeout and
# label.  The test drives the recovery with a fake recognizer (no models).
target_sources(grparse_core PRIVATE
  src/orientation_recovery.cpp)
if(BUILD_TESTING)
  set(GRPARSE_ORIENTATION_TESTS orientation-recovery-test)
  foreach(test_name IN LISTS GRPARSE_ORIENTATION_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_ORIENTATION_TESTS})
  set_tests_properties(${GRPARSE_ORIENTATION_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- S3 corpus eval findings: regression tests per module -------------------
# Appended as one block, like the batteries above. Each test reproduces one
# finding of eval/s3 (the bucket-driven shape battery) from a hand-built
# collector stream or document and pins the fix: value fields attributed
# whole by the merge, line-addressed provenance and page destinations in the
# integrity walk, the sheet fold's empty-sheet, formula-header and
# header-band shapes,
# routing by bytes for names that say nothing, the mimetype ladder's
# generic-text rule, a failed leg's status text, and the collector channels'
# message limits. They own no sources.
if(BUILD_TESTING)
  set(GRPARSE_S3_EVAL_TESTS
    document-merge-value-fields-test
    docling-integrity-destinations-test
    docling-map-sheet-shape-test
    sheet-header-band-test
    workbook-cells-test
    docling-map-trailing-pictures-test
    docling-map-office-layout-test
    collector-route-by-bytes-test
    content-sniff-precedence-test
    document-collectors-status-test
    collector-channel-limits-test)
  foreach(test_name IN LISTS GRPARSE_S3_EVAL_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_S3_EVAL_TESTS})
  set_tests_properties(${GRPARSE_S3_EVAL_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- unit coverage: geometry, render seams, per-renderer exports -----------
# Appended as one block, like the batteries above. These tests own no sources
# of their own; they cover units that had none (document geometry, display
# width, the load-time normalizations, the target step, the renderer seams),
# give each export renderer a file of its own, pin the mimetype ladder rung by
# rung for the sniffer rewrite, and hold every renderer to being a pure
# function of the document it is handed. tests/support/check.h carries the
# assertion and main() helpers the whole suite shares, so the tests directory
# joins the include path of every test target registered above.
if(BUILD_TESTING)
  set(GRPARSE_UNIT_TESTS
    content-sniff-ladder-test
    display-width-test
    doclang-renderer-test
    doctags-renderer-test
    document-geometry-test
    html-renderer-test
    image-ref-test
    json-key-order-test
    json-reader-test
    latex-renderer-test
    markdown-renderer-test
    mediawiki-input-test
    load-normalization-test
    pdf-form-widgets-test
    pdf-catalog-test
    render-determinism-test
    render-map-order-test
    renderer-base-test
    server-config-test
    structured-data-test
    target-step-test
    vtt-renderer-test
    extraction-contract-test
    warning-test)
  foreach(test_name IN LISTS GRPARSE_UNIT_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_UNIT_TESTS})
  set_tests_properties(${GRPARSE_UNIT_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # The DocLang archive cases read the packed members back with miniz's
  # ZIP reader.
  target_link_libraries(doclang-renderer-test PRIVATE miniz)
  # The MediaWiki probe cases compress their gzip inputs with miniz.
  target_link_libraries(mediawiki-input-test PRIVATE miniz)
  # The startup report lives in the server's own source, not the library.
  target_sources(server-config-test PRIVATE src/server_config.cpp)
  target_include_directories(server-config-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  # The shared test helpers are reached as "support/check.h" from any test
  # source, whatever subdirectory it sits in.
  foreach(test_name IN LISTS GRPARSE_TESTS GRPARSE_DATA_TESTS GRPARSE_DRIFT_TESTS
                            GRPARSE_CHART_TESTS GRPARSE_ORIENTATION_TESTS
                            GRPARSE_S3_EVAL_TESTS GRPARSE_UNIT_TESTS GRPARSE_VLM_TESTS)
    target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  endforeach()
endif()

# ---- performance regression tier (#251) --------------------------------------
# grparse-bench times six cases over fixed in-memory fixtures (no models, no
# network) and compares them with tests/bench/baseline.textproto, a typed
# BenchBaseline in a test-only proto read with TextFormat, like the storage
# fixture's config above. It carries the `bench` tier label
# (cmake/TestTiers.cmake), so the image builds compile it with grparse-tests
# but never run it; it skips (77) unless GRPARSE_BENCH_ENFORCE=1, which the
# nightly sets, turns a case slower than baseline x 1.5 into a failure.
# bench-baseline-test is a unit test: the baseline parses and names every
# case. The source tree's path is a define of those two translation units
# only, so --record knows which file to rewrite.
if(BUILD_TESTING)
  set(BENCH_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/bench_proto")
  file(MAKE_DIRECTORY "${BENCH_PROTO_DIR}")
  add_custom_command(
    OUTPUT "${BENCH_PROTO_DIR}/bench_baseline.pb.cc" "${BENCH_PROTO_DIR}/bench_baseline.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/bench
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${BENCH_PROTO_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench_baseline.proto
    DEPENDS tests/bench/bench_baseline.proto protoc
    VERBATIM)
  add_library(grparse_bench_baseline STATIC "${BENCH_PROTO_DIR}/bench_baseline.pb.cc")
  target_include_directories(grparse_bench_baseline PUBLIC "${BENCH_PROTO_DIR}")
  target_link_libraries(grparse_bench_baseline PUBLIC grparse_proto)
  set_source_files_properties(tests/bench/grparse_bench.cpp tests/bench/bench_baseline_test.cpp
    PROPERTIES COMPILE_DEFINITIONS "GRPARSE_BENCH_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
  add_executable(grparse-bench tests/bench/grparse_bench.cpp)
  target_link_libraries(grparse-bench PRIVATE grparse_core grparse_bench_baseline grparse_flags)
  add_executable(bench-baseline-test tests/bench/bench_baseline_test.cpp)
  target_link_libraries(bench-baseline-test PRIVATE grparse_bench_baseline grparse_flags)
  foreach(target_name grparse-bench bench-baseline-test)
    target_include_directories(${target_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    add_test(NAME ${target_name} COMMAND ${target_name})
  endforeach()
  add_dependencies(grparse-tests grparse-bench bench-baseline-test)
  # Serial, so a parallel ctest run does not time the cases against each
  # other; the issue's budget is under 60 s on the self-hosted runner.
  set_tests_properties(grparse-bench PROPERTIES
    LABELS grparse SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 300)
  set_tests_properties(bench-baseline-test PROPERTIES
    LABELS grparse TIMEOUT ${GRPARSE_TEST_TIMEOUT})
endif()

include(cmake/Embeddings.cmake)
include(cmake/LevelZero.cmake)
include(cmake/TensorRt.cmake)
include(cmake/FormKeying.cmake)
include(cmake/FormKeyingFold.cmake)
# ---- golden corpus: every InputFormat has a fixture, read directly --------
# Appended as one block. The corpus manifest (tests/golden/
# corpus_manifest.textproto) is typed by a test-only proto that imports the
# staged parse_types.proto for its InputFormat and Collector enums, so it is
# compiled by its own protoc step against the staged tree. The test reads
# tests/golden/corpus itself, sniffs and routes every fixture, and needs no
# service: it is unit tier.
if(BUILD_TESTING)
  set(GOLDEN_MANIFEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/golden_manifest")
  file(MAKE_DIRECTORY "${GOLDEN_MANIFEST_DIR}")
  add_custom_command(
    OUTPUT "${GOLDEN_MANIFEST_DIR}/corpus_manifest.pb.cc"
           "${GOLDEN_MANIFEST_DIR}/corpus_manifest.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden
         --proto_path=${STAGED_PROTO_DIR}
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${GOLDEN_MANIFEST_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/corpus_manifest.proto
    DEPENDS tests/golden/corpus_manifest.proto parse_types.proto protoc
    VERBATIM)
  add_library(grparse_golden_manifest STATIC "${GOLDEN_MANIFEST_DIR}/corpus_manifest.pb.cc")
  target_include_directories(grparse_golden_manifest PUBLIC "${GOLDEN_MANIFEST_DIR}")
  target_link_libraries(grparse_golden_manifest PUBLIC grparse_proto)
  add_executable(golden-corpus-test tests/golden_corpus_test.cpp)
  target_include_directories(golden-corpus-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_link_libraries(golden-corpus-test PRIVATE grparse_core grparse_golden_manifest grparse_flags)
  add_test(NAME golden-corpus-test COMMAND golden-corpus-test)
  add_dependencies(grparse-tests golden-corpus-test)
  set_tests_properties(golden-corpus-test PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse
    ENVIRONMENT "GRPARSE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# ---- Repository target: a conversion saved in a document repository ---------
# Appended as one block (src/targets/repository_target.h). An add-on: the
# server dials the repository only when a request names RepositoryTarget and
# GRPARSE_REPOSITORY_TARGET says where it is, so nothing here changes a
# deployment that has none. The contract is protomolt's parts-based
# DocumentService and the files it imports, vendored byte-identical under
# repository/ at their own import paths and pinned in collectors/PINS.tsv.
# They are staged with configure_file like every other contract, so
# scripts/stage-protos.py and the proto-contract job see the tree protoc
# compiles. Only the service file gets gRPC stubs.
configure_file(repository/ai/protomolt/proto/meta/v1/metadata.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/meta/v1/metadata.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/projection/v1/projection.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/projection/v1/projection.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/semantic/v1/semantic.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/semantic/v1/semantic.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/address.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/address.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/any_resolution.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/any_resolution.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/document.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/document.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/document_publication.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/document_publication.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/manifest.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/manifest.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/schema_asset_reference.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/schema_asset_reference.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/schema_occurrence.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/schema_occurrence.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v1/security.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v1/security.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v2/document_service.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v2/document_service.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v2/errors.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v2/errors.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v2/events.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v2/events.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/repo/v2/manifest.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v2/manifest.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/types/v1/concepts.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/types/v1/concepts.proto" COPYONLY)
configure_file(repository/ai/protomolt/proto/validate/v1/validate.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/validate/v1/validate.proto" COPYONLY)
configure_file(repository/buf/validate/validate.proto
  "${STAGED_PROTO_DIR}/buf/validate/validate.proto" COPYONLY)
set(REPOSITORY_PROTO_FILES
  ai/protomolt/proto/meta/v1/metadata.proto
  ai/protomolt/proto/projection/v1/projection.proto
  ai/protomolt/proto/repo/semantic/v1/semantic.proto
  ai/protomolt/proto/repo/v1/address.proto
  ai/protomolt/proto/repo/v1/any_resolution.proto
  ai/protomolt/proto/repo/v1/document.proto
  ai/protomolt/proto/repo/v1/document_publication.proto
  ai/protomolt/proto/repo/v1/manifest.proto
  ai/protomolt/proto/repo/v1/schema_asset_reference.proto
  ai/protomolt/proto/repo/v1/schema_occurrence.proto
  ai/protomolt/proto/repo/v1/security.proto
  ai/protomolt/proto/repo/v2/document_service.proto
  ai/protomolt/proto/repo/v2/errors.proto
  ai/protomolt/proto/repo/v2/events.proto
  ai/protomolt/proto/repo/v2/manifest.proto
  ai/protomolt/proto/types/v1/concepts.proto
  ai/protomolt/proto/validate/v1/validate.proto
  buf/validate/validate.proto
)
set(REPOSITORY_SERVICE_PROTO
  "${STAGED_PROTO_DIR}/ai/protomolt/proto/repo/v2/document_service.proto")
set(REPOSITORY_PROTOS)
set(REPOSITORY_PROTO_SOURCES)
set(REPOSITORY_GENERATED_SOURCES)
set(REPOSITORY_GENERATED)
foreach(repository_proto IN LISTS REPOSITORY_PROTO_FILES)
  string(REGEX REPLACE "\\.proto$" "" repository_stem "${repository_proto}")
  list(APPEND REPOSITORY_PROTOS "${STAGED_PROTO_DIR}/${repository_proto}")
  list(APPEND REPOSITORY_PROTO_SOURCES "repository/${repository_proto}")
  list(APPEND REPOSITORY_GENERATED_SOURCES "${GENERATED_DIR}/${repository_stem}.pb.cc")
  list(APPEND REPOSITORY_GENERATED
    "${GENERATED_DIR}/${repository_stem}.pb.cc" "${GENERATED_DIR}/${repository_stem}.pb.h")
endforeach()
set(REPOSITORY_SERVICE_GENERATED
  "${GENERATED_DIR}/ai/protomolt/proto/repo/v2/document_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/proto/repo/v2/document_service.grpc.pb.h")
add_custom_command(
  OUTPUT ${REPOSITORY_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       ${REPOSITORY_PROTOS}
  DEPENDS ${REPOSITORY_PROTO_SOURCES} protoc
  VERBATIM)
add_custom_command(
  OUTPUT ${REPOSITORY_SERVICE_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${REPOSITORY_SERVICE_PROTO}
  DEPENDS ${REPOSITORY_PROTO_SOURCES} ${REPOSITORY_GENERATED} protoc grpc_cpp_plugin
  VERBATIM)
target_sources(grparse_proto PRIVATE ${REPOSITORY_GENERATED_SOURCES}
  "${GENERATED_DIR}/ai/protomolt/proto/repo/v2/document_service.grpc.pb.cc")
target_sources(grparse_core PRIVATE src/targets/repository_target.cpp)
if(BUILD_TESTING)
  add_executable(repository-target-test tests/repository_target_test.cpp)
  target_include_directories(repository-target-test PRIVATE tests)
  target_link_libraries(repository-target-test PRIVATE grparse_core grparse_flags)
  add_test(NAME repository-target-test COMMAND repository-target-test)
  add_dependencies(grparse-tests repository-target-test)
  set_tests_properties(repository-target-test PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # Needs a running document repository (GRPARSE_E2E_REPOSITORY); the header
  # of the test says how to point it at one.
  add_executable(repository-target-e2e-test tests/repository_target_e2e_test.cpp)
  target_include_directories(repository-target-e2e-test PRIVATE tests)
  target_link_libraries(repository-target-e2e-test PRIVATE grparse_core grparse_flags)
  add_test(NAME repository-target-e2e-test COMMAND repository-target-e2e-test)
  add_dependencies(grparse-tests repository-target-e2e-test)
  set_tests_properties(repository-target-e2e-test PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse SKIP_RETURN_CODE 77)
endif()

# Tier labels for every test above, the compose-stack suites, and the
# check that keeps each test in exactly one tier (#244).
include(cmake/TestTiers.cmake)
