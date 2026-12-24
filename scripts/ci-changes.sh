#!/bin/sh
# Decides whether a pull request needs the cuda and openvino image legs
# (#241). Reads the changed paths, one per line, on stdin and prints
# "ep=true" or "ep=false" for $GITHUB_OUTPUT.
#
# The three image jobs run the same ctest suite and only cpu-image has the
# models, so what the cuda and openvino legs add on a PR is compiling the
# execution-provider code and boot-proving their runtime closures. They run
# when one of those inputs, or the CI plumbing they share, changes; main
# pushes (publish.yml), the pull request from develop to main, the `ci:full`
# label and manual runs build all of them regardless (the workflow's own
# condition).
#
# A build file counts too, except those that list sources and tests or hold
# what every image shares: nearly every pull request adds a line to one of
# them, and in four days that alone built the other images in 56 of 155 runs.
# Such a file may not choose a device package, find a device library, fetch a
# dependency, ask for the processor or name a test that only one image has;
# scripts/test/ci-changes-test.sh looks for that. What they do hold can still
# fail in one image alone, as any changed source file can: a warning flag, a
# test limit, the order of the include() lines in CMakeLists.txt. The pull
# request from develop to main builds them all, and so does main.
#
#   git diff --name-only "$BASE"...HEAD | sh scripts/ci-changes.sh
set -eu

ep=false
while IFS= read -r path; do
  case "$path" in
    Dockerfile|Dockerfile.openvino|.dockerignore) ep=true ;;
    CMakeLists.txt|cmake/TestCases.cmake|cmake/CheckTestCases.cmake|cmake/TestTiers.cmake) ;;
    cmake/Chunking.cmake|cmake/Contracts.cmake|cmake/Enrichment.cmake|cmake/FormKeyingFold.cmake) ;;
    cmake/*|patches/*|compat/*) ep=true ;;
    src/ort_session_ep.cpp|src/embeddings/*|src/embedding.cpp|src/embed_text_client.cpp) ep=true ;;
    src/inference_model.cpp|src/tensorrt/*|tests/tensorrt_model_test.cpp) ep=true ;;
    src/level_zero_model.*|src/levelzero/*|tests/level_zero_*) ep=true ;;
    include/grparse/embedding.h) ep=true ;;
    scripts/stage-runtime-closure.sh|scripts/smoke-test.sh) ep=true ;;
    scripts/find-seed.sh|scripts/ccache-mount.sh|scripts/build-jobs.sh|scripts/stamp-sources.sh) ep=true ;;
    scripts/fetch-embedding-model.sh|scripts/test/fetch-embedding-model-test.sh) ep=true ;;
    scripts/ci-changes.sh|.github/workflows/ci.yml) ep=true ;;
  esac
done
echo "ep=$ep"
