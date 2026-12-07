#!/usr/bin/env bash
# Renders the single-file stack for each GPU vendor and checks that compose
# accepts it from an empty directory, that it carries only its own vendor's
# VLM server, no build context, no host path and no private host name.
# Config only: no image is pulled and no container starts.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT

fail() { echo "single-compose-test: $1" >&2; exit 1; }

for vendor in nvidia intel; do
  other=intel; [[ "$vendor" == intel ]] && other=nvidia
  file="$work/compose.$vendor.yaml"
  python3 "$root/scripts/single-compose.py" "$vendor" --tag 9.9.9 --out "$file"
  (cd "$work" && docker compose -f "$file" config --quiet)
  services=$(cd "$work" && docker compose -f "$file" config --services)
  grep -qx "vlm-server-$vendor" <<<"$services" || fail "$vendor: no vlm-server-$vendor"
  grep -q -- "-$other\$" <<<"$services" && fail "$vendor: carries a $other service"
  for name in grparse pdfium shell proxy enrich vlm-convert models asr asr-models; do
    grep -qx "$name" <<<"$services" || fail "$vendor: service $name missing"
  done
  grep -qx lighton-ocr <<<"$services" && fail "$vendor: lighton-ocr is in the file"
  grep -q '^ *build:' "$file" && fail "$vendor: a build context is left"
  grep -q 'STACK_TAG:-latest' "$file" && fail "$vendor: --tag did not replace the default tag"
  grep -q 'pipestreamai/grparse:${STACK_TAG:-9.9.9}' "$file" || fail "$vendor: grparse image not pinned by --tag"
  grep -qi 'ts\.net' "$file" && fail "$vendor: a tailnet host name is left"
  # Inline config content cannot be written into a read-only service.
  python3 - "$file" <<'PY' || fail "$vendor: a read-only service takes an inline config"
import sys, yaml
doc = yaml.safe_load(open(sys.argv[1]))
inline = {n for n, c in doc.get("configs", {}).items() if "content" in c}
bad = [n for n, s in doc["services"].items() if s.get("read_only")
       and any((c if isinstance(c, str) else c.get("source")) in inline for c in s.get("configs", []))]
sys.exit(1 if bad else 0)
PY
  grep -qF '${GRPARSE_HTTP_PORT:-8080}:8080' "$file" || fail "$vendor: proxy host port is fixed"
  grep -qF '${GRPARSE_GRPC_PORT:-50051}:50051' "$file" || fail "$vendor: gRPC host port is fixed"
  grep -q 'set \$\$shell' "$file" || fail "$vendor: nginx.conf not inlined with its variables escaped"
  # The fetch scripts must keep their doubled dollars, or compose would fill
  # them from the host's environment at `up` and the download URL would be empty.
  grep -qF '$${VLM_MODEL_REPO}' "$file" || fail "$vendor: vlm-fetch script lost its escaped variables"
  grep -qF '$${ASR_MODEL_REPO}' "$file" || fail "$vendor: asr-fetch script lost its escaped variables"
done
grep -q 'gpus:' "$work/compose.nvidia.yaml" || fail "nvidia: no gpus reservation"
grep -q '/dev/dri' "$work/compose.intel.yaml" || fail "intel: no /dev/dri device"
grep -q 'gpus:' "$work/compose.intel.yaml" && fail "intel: an NVIDIA gpus reservation is left"
grep -q 'pipestreamai/grpc-asr:${STACK_TAG:-9.9.9}$' "$work/compose.nvidia.yaml" || fail "nvidia: asr is not the CUDA image"
grep -q 'pipestreamai/grpc-asr:${STACK_TAG:-9.9.9}-openvino$' "$work/compose.intel.yaml" || fail "intel: asr is not the Intel image"
grep -q 'asr-openvino-cache:' "$work/compose.intel.yaml" || fail "intel: asr lost its kernel cache volume"
echo "single-compose-test: OK (config only; no containers, images, or machine tests run)"
