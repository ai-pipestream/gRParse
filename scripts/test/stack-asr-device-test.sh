#!/usr/bin/env bash
# grpc-asr runs on the same device as gRParse in every stack variant:
#   compose.stack.yaml                 the CUDA image (pipestreamai/grpc-asr:<tag>)
#                                      with `gpus: all`
#   + compose.stack.cpu.yaml           the -cpu image, no GPU request
#   + compose.stack.openvino.yaml      the -openvino image, the render device,
#                                      no NVIDIA GPU request
#
#   scripts/test/stack-asr-device-test.sh [repo-root]
#
# The asr block of each file is read as text, so the check runs inside the
# image builds, where there is no docker. Where `docker compose` exists the
# merged configuration of each variant is rendered and checked as well; the
# last line says which checks ran.
set -euo pipefail

root=${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
failed=0
fail() { echo "stack-asr-device: $*" >&2; failed=1; }

# The lines of one service block (four-space keys under `  <service>:`).
block() {
  awk -v want="$2" '
    /^services:[ \t]*$/ { inside = 1; next }
    /^[^ #\t]/ { inside = 0 }
    inside && /^  [A-Za-z0-9_-]+:[ \t]*$/ { name = $1; sub(/:$/, "", name); next }
    inside && name == want && /^    [^ ]/ { print }
  ' "$1"
}

has_line() {  # file service exact-line
  block "$1" "$2" | grep -qxF "$3" || fail "$1: service $2 lacks the line '$3'"
}

has_line "$root/compose.stack.yaml" asr '    image: pipestreamai/grpc-asr:${STACK_TAG:-latest}'
has_line "$root/compose.stack.yaml" asr '    gpus: all'
has_line "$root/compose.stack.cpu.yaml" asr '    image: pipestreamai/grpc-asr:${STACK_TAG:-latest}-cpu'
has_line "$root/compose.stack.cpu.yaml" asr '    gpus: !reset null'
has_line "$root/compose.stack.openvino.yaml" asr '    image: pipestreamai/grpc-asr:${STACK_TAG:-latest}-openvino'
has_line "$root/compose.stack.openvino.yaml" asr '    gpus: !reset null'

rendered=no
if command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1 &&
   command -v python3 >/dev/null 2>&1; then
  rendered=yes
  check_variant() {  # label expected-image gpu(yes|no) render-device(yes|no) overlay...
    local label=$1 image=$2 gpu=$3 dri=$4
    shift 4
    local args=(-f "$root/compose.stack.yaml")
    for overlay in "$@"; do args+=(-f "$root/$overlay"); done
    local summary
    if ! summary=$(STACK_TAG= docker compose "${args[@]}" --profile heavy config --format json 2>/dev/null |
        python3 -c '
import json, sys
asr = json.load(sys.stdin)["services"]["asr"]
gpu = "yes" if asr.get("gpus") else "no"
dri = "yes" if any(d.get("source") == "/dev/dri" for d in asr.get("devices", [])) else "no"
print(asr.get("image"), gpu, dri)'); then
      fail "$label: docker compose config did not render"
      return
    fi
    [ "$summary" = "$image $gpu $dri" ] ||
      fail "$label: asr renders as '$summary', wanted '$image $gpu $dri'"
  }
  check_variant cuda pipestreamai/grpc-asr:latest yes no
  check_variant cpu pipestreamai/grpc-asr:latest-cpu no no compose.stack.cpu.yaml
  check_variant openvino pipestreamai/grpc-asr:latest-openvino no yes compose.stack.openvino.yaml
fi

[ "$failed" = 0 ] || exit 1
echo "stack-asr-device-test: OK (text checks; rendered checks: $rendered)"
