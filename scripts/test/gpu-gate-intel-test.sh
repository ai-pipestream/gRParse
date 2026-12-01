#!/usr/bin/env bash
# GPU gate for the Intel image: runs the kernels of src/levelzero/ on a real
# Intel GPU and compares them with ONNX Runtime on CPU.  CI's own runners
# have no Intel GPU, so every test of the Level Zero runtime skips there;
# this is the receipt from a host that has one (krick-1's Arc Pro B70 is the
# fleet's).
#
#   scripts/test/gpu-gate-intel-test.sh <openvino-image> <models>
#
# <models> is a directory, or the name of a Docker volume, holding the files
# of models/MANIFEST.  A job that runs in a container and talks to the
# host's Docker daemon passes a volume: a path inside the job container
# means nothing to the daemon.
#
# Steps, each a container from <image> with the render node passed in:
#   1. grparse-ocr-check: the three OCR nets and the table encoder at
#      several shapes, odd ones included, in float and in half, with the
#      runtime's working memory filled with NaN before every call, so a
#      kernel that reads what it was not given fails instead of passing on
#      stale data;
#   2. grparse-exact-conv-check: single-convolution models with small
#      integer weights and inputs, so every sum is exact in float and in
#      half and each output must equal a plain loop's bit for bit: dense,
#      depthwise, strides, odd planes, batches.  A tolerance cannot hide a
#      kernel that reads the wrong element here;
#   3. grparse-table-decoder-check: the table decoder against the CPU path
#      on real table crops;
#   4. grparse-layout-check: the layout detectors on real pages, every query
#      the reference scores 0.2 or more with its label, score and box;
#   5. grparse-figure-check: the figure classifier on real images, the same
#      best class and every logit.
#
# A kernel that faults or hangs resets the GPU for every process on the
# host, so the gate is built to do that at most once:
#   - one gate at a time on a host: it holds GRPARSE_GPU_GATE_LOCK (default
#     /tmp/grparse-gpu-gate.lock) for its whole run, and so can a person who
#     wants the GPU to themselves;
#   - it refuses to start while the kernel log shows a GPU reset in the last
#     GRPARSE_GPU_GATE_QUIET_MINUTES (default 10): something else on the
#     host is already faulting, and a result taken then would be noise;
#   - after each step it reads the kernel log for a reset or a timed-out
#     job since the step began, and stops there, loudly, without running
#     the next step and without retrying;
#   - a step has GRPARSE_GPU_GATE_STEP_SECONDS (default 900).
# It never skips: no GPU, no kernel log to read, or a check that reports a
# skip are all failures, so a host that lost its GPU cannot pass.
#
# The kernel log is read with journalctl: the host's own when this runs on
# the host, or the journal directory in GRPARSE_GPU_GATE_JOURNAL_DIR when it
# runs in a container that has the host's /var/log/journal mounted.
set -euo pipefail
image=${1:?openvino image}
models=${2:?models directory or volume}
render=${GRPARSE_GPU_GATE_RENDER_NODE:-/dev/dri/renderD128}
lock=${GRPARSE_GPU_GATE_LOCK:-/tmp/grparse-gpu-gate.lock}
quiet_minutes=${GRPARSE_GPU_GATE_QUIET_MINUTES:-10}
step_seconds=${GRPARSE_GPU_GATE_STEP_SECONDS:-900}
journal_dir=${GRPARSE_GPU_GATE_JOURNAL_DIR:-}
root=$(cd "$(dirname "$0")/../.." && pwd)

fail() {
  echo "gpu-gate-intel: FAIL: $*" >&2
  exit 1
}

# Kernel messages since a time ("-10min", "@<epoch seconds>").
kernel_log() {
  local since=$1
  shift
  if [ -n "$journal_dir" ]; then
    journalctl -D "$journal_dir" --no-pager -o short-iso --since "$since" "$@" _TRANSPORT=kernel
  else
    journalctl -k --no-pager -o short-iso --since "$since" "$@"
  fi
}

# The lines the xe and i915 drivers write when a job hangs or faults.
gpu_resets() {
  local log
  log=$(kernel_log "$1") || fail "the kernel log cannot be read (journalctl failed); a reset could not be seen"
  printf '%s\n' "$log" | grep -E '(xe|i915) .*(Timedout job|Engine reset|GT[0-9]*: reset|exec queue reset|GPU HANG)' || true
}

# journalctl exits 0 with no journal to read, so ask it for a kernel line.
newest=$(kernel_log "-30days" -n 1 2>/dev/null || true)
case "$newest" in
  *" kernel: "*) ;;
  *) fail "the kernel log cannot be read; run on the host, or mount its /var/log/journal and set GRPARSE_GPU_GATE_JOURNAL_DIR" ;;
esac
[ -e "$render" ] || fail "no $render here: this host has no Intel GPU, or the job's container was not given it"
render_group=$(stat -c %g "$render")
docker image inspect "$image" >/dev/null 2>&1 || fail "no image $image"
docker run --rm --entrypoint sh "$image" \
  -c 'command -v grparse-ocr-check && command -v grparse-exact-conv-check && command -v grparse-table-decoder-check &&
      command -v grparse-layout-check && command -v grparse-figure-check' >/dev/null ||
  fail "$image lacks one of grparse-ocr-check, grparse-exact-conv-check, grparse-table-decoder-check, grparse-layout-check and grparse-figure-check (not an Intel image?)"

# Opened for reading: a lock file another user made in a sticky /tmp cannot
# be opened for writing, and flock needs no more.
[ -e "$lock" ] || (umask 000 && : > "$lock")
exec 9<"$lock"
if ! flock -n 9; then
  echo "gpu-gate-intel: another gate holds $lock; waiting for it"
  flock 9
fi

recent=$(gpu_resets "-${quiet_minutes}min")
if [ -n "$recent" ]; then
  printf '%s\n' "$recent" | tail -5 >&2
  fail "the GPU was reset in the last $quiet_minutes minutes by something else; not adding to it. Run again when the kernel log is quiet"
fi

# The checks read tests/data; it travels into a volume the same way for a
# job in a container and for a person on the host.
# Names of its own (a job in a container is always pid 1): the container
# is removed by name on the way out, so a step cut short by its timeout
# leaves no kernel running behind it.
run="grparse-gpu-gate-$(od -An -N4 -tx4 /dev/urandom | tr -d ' ')"
data="$run-data"
cleanup() {
  docker rm -f "$run" >/dev/null 2>&1 || true
  docker volume rm -f "$data" >/dev/null 2>&1 || true
}
trap cleanup EXIT
docker volume create "$data" >/dev/null
tar -C "$root/tests/data" -cf - span_table.png report_page.png bar_chart.png qr_code.png |
  docker run --rm -i --user 0 -v "$data:/data" --entrypoint tar "$image" -xf - -C /data

step() {
  local check=$1 started code
  started=$(date +%s)
  echo "== $check"
  set +e
  timeout "$step_seconds" docker run --rm --name "$run" --device "$render" \
    --group-add "$render_group" \
    -v "$models:/models:ro" -v "$data:/data:ro" \
    -e GRPARSE_TEST_MODELS_DIR=/models -e GRPARSE_TEST_DATA_DIR=/data -e GRPARSE_TEST_REQUIRE_MODELS=1 \
    --entrypoint "$check" "$image"
  code=$?
  set -e
  docker rm -f "$run" >/dev/null 2>&1 || true
  local resets
  resets=$(gpu_resets "@$started")
  if [ -n "$resets" ]; then
    printf '%s\n' "$resets" >&2
    fail "$check: THE GPU WAS RESET during this step (exit $code). Every process using the GPU on this host lost its work. Stopping here; do not rerun until the kernel that faulted is found"
  fi
  [ "$code" != 77 ] || fail "$check skipped (exit 77): no Intel GPU in the container, or a model file is missing"
  [ "$code" != 124 ] || fail "$check ran past $step_seconds seconds"
  [ "$code" = 0 ] || fail "$check failed (exit $code)"
}

step grparse-ocr-check
step grparse-exact-conv-check
step grparse-table-decoder-check
step grparse-layout-check
step grparse-figure-check
echo "gpu-gate-intel: PASS ($image): the kernels match ONNX Runtime on CPU and the GPU was not reset"
