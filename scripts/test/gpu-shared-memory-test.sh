#!/usr/bin/env bash
# gRParse on a GPU that shares the system's memory (a Jetson), next to
# whatever else runs on the host: does it finish real documents without the
# kernel running out of memory?
#
#   scripts/test/gpu-shared-memory-test.sh [--shortage] <cuda-image> <pdfium-image> <models-dir> <docs-dir>
#
# On such a board the GPU and every process draw on the same memory, so a
# shortage does not show up as a failed GPU allocation that
# GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS can wait out: the kernel kills a
# process. Cases, each on the PDFs directly in <docs-dir>:
#   one     one document at a time, one TensorRT run
#   four    four documents at a time, two TensorRT runs
#   shortage (only with --shortage) one document at a time while another
#           process holds all but GRPARSE_SHORTAGE_FREE_MB (default 600).
#           Every document must parse or fail for want of memory, and
#           gRParse must not be killed. The wait is cut to
#           GRPARSE_SHORTAGE_WAIT_S (default 20). Then the memory is given
#           back, and every document must parse.
# In "one" and "four" every document must parse, gRParse must not be killed
# and MemAvailable must stay above GRPARSE_MIN_FREE_MB (default 300). In all
# cases the containers that ran before must still run and not have restarted.
#
# This test's own containers carry a high OOM score, so a shortage ends them
# and not a neighbour. Engines are kept in the volume named by
# GRPARSE_ENGINE_VOLUME (default grparse-gpu-engines, which stays): building
# them takes about 17 minutes on an Orin Nano. GRPARSE_SHORTAGE_ONLY=1 skips
# "one" and "four". GRPARSE_GPU_RUN_ARGS (default "--runtime nvidia -e NVIDIA_VISIBLE_DEVICES=all") gives the GPU. DOCKER
# (default docker) may be "sudo -n docker".
set -euo pipefail

shortage=0
if [ "${1:-}" = --shortage ]; then shortage=1; shift; fi
image=${1:?cuda image}
pdfium=${2:?pdfium image}
models=$(realpath "${3:?models dir}")
docs=$(realpath "${4:?docs dir}")
read -r -a docker <<< "${DOCKER:-docker}"
read -r -a gpu <<< "${GRPARSE_GPU_RUN_ARGS:---runtime nvidia -e NVIDIA_VISIBLE_DEVICES=all}"
engines=${GRPARSE_ENGINE_VOLUME:-grparse-gpu-engines}
min_free=${GRPARSE_MIN_FREE_MB:-300}
shortage_free=${GRPARSE_SHORTAGE_FREE_MB:-600}
boot_seconds=${GRPARSE_GPU_BOOT_SECONDS:-3600}
name=grparse-shared-memory-$$
work=$(mktemp -d)
failures=0
sampler=
ballast=

stop_stack() {
  "${docker[@]}" rm -f "$name-server" "$name-pdfium" >/dev/null 2>&1 || true
}
# tail keeps its last line in memory, and zeros hold no line end.
hold_memory() {  # MB
  mkfifo "$work/hold"
  tail -n 1 < "$work/hold" > /dev/null &
  ballast=$!
  exec 9> "$work/hold"
  head -c "${1}M" /dev/zero >&9
}
release_memory() {
  [ -n "$ballast" ] || return 0
  kill "$ballast" 2>/dev/null || true
  exec 9>&-
  ballast=
}
cleanup() {
  [ -z "$sampler" ] || kill "$sampler" 2>/dev/null || true
  release_memory
  stop_stack
  "${docker[@]}" network rm "$name" >/dev/null 2>&1 || true
  rm -rf "$work"
}
trap cleanup EXIT
fail() { echo "gpu-shared-memory: FAIL: $*" >&2; failures=$((failures + 1)); }
available_mb() { awk '/^MemAvailable/{print int($2 / 1024)}' /proc/meminfo; }
neighbours() {
  "${docker[@]}" ps --no-trunc --format '{{.ID}} {{.Names}}' | grep -v " $name-" | sort |
    while read -r id label; do
      echo "$label $("${docker[@]}" inspect -f '{{.State.StartedAt}} {{.RestartCount}}' "$id")"
    done
}

shopt -s nullglob
pdfs=("$docs"/*.pdf)
[ ${#pdfs[@]} -gt 0 ] || { echo "gpu-shared-memory: no PDFs in $docs" >&2; exit 1; }
"${docker[@]}" network create "$name" >/dev/null
neighbours > "$work/before"

start_stack() {  # RUNS PAGE_WORKERS [WAIT_SECONDS]
  stop_stack
  "${docker[@]}" run -d --name "$name-pdfium" --network "$name" --oom-score-adj 800 "$pdfium" >/dev/null
  "${docker[@]}" run -d --name "$name-server" --network "$name" --oom-score-adj 900 "${gpu[@]}" \
    -v "$models:/models:ro" -v "$engines:/var/cache/tensorrt" \
    -e GRPARSE_TENSORRT_CACHE_DIR=/var/cache/tensorrt -e GRPARSE_PDF_BACKEND="$name-pdfium:50069" \
    -e GRPARSE_TENSORRT_RUNS="$1" -e GRPARSE_PAGE_WORKERS="$2" \
    -e GRPARSE_MEMORY_WAIT_SECONDS="${3:-300}" "$image" >/dev/null
  local waited=0
  until "${docker[@]}" logs "$name-server" 2>&1 | grep -q '^gRParse listening on'; do
    if [ "$("${docker[@]}" inspect -f '{{.State.Running}}' "$name-server")" != true ] || [ "$waited" -ge "$boot_seconds" ]; then
      "${docker[@]}" logs "$name-server" 2>&1 | tail -20 >&2
      echo "gpu-shared-memory: FAIL: gRParse did not start" >&2
      exit 1
    fi
    sleep 2
    waited=$((waited + 2))
  done
}

convert() {  # PDF: one line "ok|failed NAME" in the case's result file
  if "${docker[@]}" run --rm --network "$name" --oom-score-adj 800 --memory 512m -v "$docs:/docs:ro" \
    -e GRPARSE_STREAM_CLIENT_DEADLINE_S=1800 --entrypoint /usr/local/bin/grparse-stream-client \
    "$image" "/docs/$(basename "$1")" "$name-server:50051" > "$work/last-$(basename "$1").log" 2>&1; then
    echo "ok $(basename "$1")"
  else
    # The client's page lines can come after its error.
    echo "failed $(basename "$1"): $( (grep ' failed: ' "$work/last-$(basename "$1").log" || cat "$work/last-$(basename "$1").log") | tail -1 | cut -c1-200)"
  fi
}

# Drops the conversions that ended from `running`. Not `jobs`: inside $(...)
# it does not see them, and every document would start at once.
running=()
most=0
prune_running() {
  local pid left=()
  for pid in ${running[@]+"${running[@]}"}; do
    ! kill -0 "$pid" 2>/dev/null || left+=("$pid")
  done
  running=(${left[@]+"${left[@]}"})
}

run_case() {  # CASE AT_ONCE
  local label=$1 at_once=$2 started=$SECONDS lowest killed ok
  most=0
  : > "$work/$label"
  : > "$work/$label.free"
  (while :; do available_mb >> "$work/$label.free"; sleep 1; done) &
  sampler=$!
  for pdf in "${pdfs[@]}"; do
    prune_running
    while [ ${#running[@]} -ge "$at_once" ]; do sleep 0.2; prune_running; done
    convert "$pdf" >> "$work/$label" &
    running+=($!)
    [ ${#running[@]} -le "$most" ] || most=${#running[@]}
  done
  for job in ${running[@]+"${running[@]}"}; do wait "$job" || true; done
  running=()
  kill "$sampler" 2>/dev/null || true
  wait "$sampler" 2>/dev/null || true
  sampler=
  lowest=$(sort -n "$work/$label.free" | head -1)
  # Docker does not always set OOMKilled when the host itself runs out of
  # memory; exit code 137 is the kernel's kill either way.
  killed=$("${docker[@]}" inspect -f '{{if or .State.OOMKilled (eq .State.ExitCode 137)}}true{{else}}false{{end}}' "$name-server")
  ok=$(grep -c '^ok ' "$work/$label" || true)
  echo "gpu-shared-memory: $label: $ok of ${#pdfs[@]} documents, at most $most at once, $((SECONDS - started)) s, lowest free ${lowest} MB, killed for memory: $killed"
  if [ "$label" = shortage ]; then
    sed -n 's/^failed [^:]*: //p' "$work/$label" | sort | uniq -c | sort -rn | head -5
    "${docker[@]}" inspect -f 'gRParse: running {{.State.Running}}, exit code {{.State.ExitCode}}' "$name-server"
    "${docker[@]}" logs "$name-server" 2>&1 | grep -v '^gRParse metrics' | tail -5
    [ "$killed" = false ] || fail "$label: the kernel killed gRParse"
    ! grep -v '^ok ' "$work/$label" | grep -vE "no (host|device) memory" >&2 || fail "$label: a document failed for another reason"
  else
    [ "$ok" -eq "${#pdfs[@]}" ] || { grep -v '^ok ' "$work/$label" >&2 || true; fail "$label: not every document parsed"; }
    [ "$killed" = false ] || fail "$label: the kernel killed gRParse"
    [ "$lowest" -ge "$min_free" ] || fail "$label: free memory fell to ${lowest} MB, under ${min_free} MB"
  fi
  neighbours > "$work/after"
  diff "$work/before" "$work/after" >&2 || fail "$label: another container stopped or restarted"
}

if [ "${GRPARSE_SHORTAGE_ONLY:-0}" != 1 ]; then
  start_stack 1 1
  run_case one 1
  start_stack 2 2
  run_case four 4
fi
if [ "$shortage" = 1 ]; then
  start_stack 1 1 "${GRPARSE_SHORTAGE_WAIT_S:-20}"
  size=$(($(available_mb) - shortage_free))
  [ "$size" -le 0 ] || hold_memory "$size"
  echo "gpu-shared-memory: shortage: $(available_mb) MB left free"
  run_case shortage 1
  release_memory
  sleep 3
  run_case after-shortage 1
fi
[ "$failures" -eq 0 ] || exit 1
echo "gpu-shared-memory: all cases passed"
