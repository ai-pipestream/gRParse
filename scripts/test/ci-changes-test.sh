#!/bin/sh
# Pins scripts/ci-changes.sh (#241): which changed paths pull the cuda and
# openvino image legs into a pull request run. Run from the repo root.
set -eu

script=scripts/ci-changes.sh
fail=0

expect() {
  want=$1
  shift
  got=$(printf '%s\n' "$@" | sh "$script")
  if [ "$got" != "ep=$want" ]; then
    echo "FAIL: [$*] gave '$got', want 'ep=$want'" >&2
    fail=1
  fi
}

# Plain first-party sources, tests, docs and eval run on cpu-image alone.
expect false src/source_parse.cpp tests/convert_options_test.cpp docs/COLLECTORS.md
expect false src/render/renderer_base.cpp include/grparse/ocr_engine.h
expect false eval/scorecard/run.py examples/web-demo/server.js README.md
expect false Dockerfile.cpu e2e/specs/proxy.spec.ts compose.stack.yaml
expect false .github/workflows/publish.yml
# So do the build files that list sources and tests.
expect false CMakeLists.txt cmake/TestCases.cmake cmake/CheckTestCases.cmake cmake/TestTiers.cmake
expect false cmake/Chunking.cmake cmake/Contracts.cmake cmake/Enrichment.cmake cmake/FormKeyingFold.cmake
# No changed paths at all (an empty diff) is not a reason for the heavy legs.
printf '' | sh "$script" | grep -qx 'ep=false' || { echo "FAIL: empty diff" >&2; fail=1; }

# Execution-provider code and the image plumbing pull both legs in.
expect true src/ort_session_ep.cpp
expect true src/inference_model.cpp
expect true src/tensorrt/tensorrt_model.cpp
expect true tests/tensorrt_model_test.cpp
expect true src/levelzero/graph_runtime.cpp
expect true src/level_zero_model.cpp
expect true tests/level_zero_ocr_test.cpp
expect true docs/COLLECTORS.md src/tensorrt/ocr_profiles.h
expect true src/source_parse.cpp src/embeddings/engine.cpp
expect true src/embeddings/nvidia_backend.cpp
expect true src/embedding.cpp
expect true src/embed_text_client.cpp
expect true include/grparse/embedding.h
expect true compat/grparse_session_ep.h
expect true Dockerfile
expect true Dockerfile.openvino
expect true CMakeLists.txt cmake/Dependencies.cmake
expect true cmake/Embeddings.cmake
expect true cmake/EmbedSpirv.cmake
expect true cmake/LevelZero.cmake
expect true cmake/TensorRt.cmake
expect true cmake/FormKeying.cmake
expect true cmake/a_new_file.cmake
expect true patches/grpc/fix.patch
expect true scripts/stage-runtime-closure.sh
expect true scripts/smoke-test.sh
expect true scripts/find-seed.sh
expect true .github/workflows/ci.yml
expect true scripts/ci-changes.sh

# A build file that does not count chooses nothing for one image alone. The
# served version string names the package, which is no choice. A model test
# without its tier would fail in the images without models only; ctest-tiers
# finds that in cpu-image.
for file in CMakeLists.txt cmake/*.cmake; do
  case "$(printf '%s\n' "$file" | sh "$script")" in ep=true) continue ;; esac
  code=$(sed 's/#.*//' "$file" | grep -vF -e 'GRPARSE_ORT_PACKAGE_NAME="${GRPARSE_ORT_PACKAGE}"' \
    -e 'find_package(Python3 COMPONENTS Interpreter)')
  for word in GRPARSE_ORT TENSORRT; do
    if printf '%s\n' "$code" | grep -qF -e "$word"; then
      echo "FAIL: $file has $word but does not pull the device images in" >&2
      fail=1
    fi
  done
  # CMake does not look at the case of a command, nor do these.
  for word in openvino level_zero level-zero ze_loader ocloc nvinfer nvonnx cuda:: grparse_cuda \
      tensorrt-model fetchcontent_ externalproject_ 'file(download' find_package find_library \
      find_path find_program enable_language system_processor crosscompiling -march; do
    if printf '%s\n' "$code" | grep -qiF -e "$word"; then
      echo "FAIL: $file has $word but does not pull the device images in" >&2
      fail=1
    fi
  done
done

# Look-alike paths stay out.
expect false src/embeddings_notes.md docs/Dockerfile.md tests/cmake_test.cpp
expect false src/tensorrt_notes.md tests/tensorrt_profiles_test.cpp

[ "$fail" -eq 0 ] && echo "ci-changes-test: ok"
exit "$fail"
