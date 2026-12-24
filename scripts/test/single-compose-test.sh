#!/usr/bin/env bash
# Renders the single-file stack for each GPU vendor and checks that compose
# accepts it from an empty directory, that it carries only its own vendor's
# VLM server (none on a Jetson, where it does not fit), no build context, no
# host path and no private host name. On a Jetson every long-running service
# also has a memory limit.
# Config only: no image is pulled and no container starts.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT

fail() { echo "single-compose-test: $1" >&2; exit 1; }

for vendor in nvidia intel jetson; do
  file="$work/compose.$vendor.yaml"
  python3 "$root/scripts/single-compose.py" "$vendor" --tag 9.9.9 --out "$file"
  (cd "$work" && docker compose -f "$file" config --quiet)
  services=$(cd "$work" && docker compose -f "$file" config --services)
  for gpu in nvidia intel; do
    if [[ "$gpu" == "$vendor" ]]; then
      grep -qx "vlm-server-$gpu" <<<"$services" || fail "$vendor: no vlm-server-$gpu"
    else
      grep -q -- "-$gpu\$" <<<"$services" && fail "$vendor: carries a $gpu service"
    fi
  done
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
  if [[ "$vendor" != jetson ]]; then
    grep -qF '$${VLM_MODEL_REPO}' "$file" || fail "$vendor: vlm-fetch script lost its escaped variables"
  fi
  grep -qF '$${ASR_MODEL_REPO}' "$file" || fail "$vendor: asr-fetch script lost its escaped variables"
done
grep -q 'gpus:' "$work/compose.nvidia.yaml" || fail "nvidia: no gpus reservation"
grep -q '/dev/dri' "$work/compose.intel.yaml" || fail "intel: no /dev/dri device"
grep -q 'gpus:' "$work/compose.intel.yaml" && fail "intel: an NVIDIA gpus reservation is left"
grep -q 'pipestreamai/grpc-asr:${STACK_TAG:-9.9.9}$' "$work/compose.nvidia.yaml" || fail "nvidia: asr is not the CUDA image"
grep -q 'pipestreamai/grpc-asr:${STACK_TAG:-9.9.9}-openvino$' "$work/compose.intel.yaml" || fail "intel: asr is not the Intel image"
grep -q 'asr-openvino-cache:' "$work/compose.intel.yaml" || fail "intel: asr lost its kernel cache volume"
# The Jetson: one memory for everything, so nothing may run without a limit.
# The published arm64 speech image has no GPU backend and must not ask for one.
# What counts is what compose makes of the file, with the services that need a
# profile, when nobody exports anything and when ENRICH_VLM_URL names a server.
jetson_config() {
  (cd "$work" && env -i PATH="$PATH" HOME="$HOME" "$@" docker compose -f compose.jetson.yaml --profile '*' config --format json)
}
jetson_config > "$work/plain.json"
jetson_config ENRICH_VLM_URL=http://pc.example:8081 ENRICH_VLM_API_KEY=k \
  VLM_ENDPOINT=http://pages.example:8082 VLM_API_KEY=v > "$work/server.json"
python3 - "$root" "$work/plain.json" "$work/server.json" <<'PY' || fail "jetson: see above"
import json, pathlib, sys
plain, server = (json.load(open(path))["services"] for path in sys.argv[2:])
bad = [n + " has no memory limit" for n, s in plain.items()
       if s.get("restart") != "no" and int(s.get("mem_limit", 0)) < 32 << 20]
bad += [n + " asks for the GPU" for n, s in plain.items()
        if n != "grparse" and (s.get("gpus") or s.get("runtime") or s.get("deploy", {}).get("resources", {}).get("reservations", {}).get("devices"))]
# One page and one engine at a time is what keeps gRParse within the board's
# 7.3 GB, and building the engines takes 3.2 GB (compose.stack.jetson.yaml). A
# setting counts only under the name gRParse reads.
sources = [path.read_text() for path in pathlib.Path(sys.argv[1], "src").rglob("*.cpp")]
for name in "GRPARSE_PAGE_WORKERS", "GRPARSE_TENSORRT_RUNS":
    if plain["grparse"]["environment"].get(name) != "1":
        bad.append("grparse does not get " + name + "=1")
    if not any('"' + name + '"' in source for source in sources):
        bad.append("grparse does not read " + name)
if not 3.2e9 <= int(plain["grparse"]["mem_limit"]) <= 7.3e9:
    bad.append("grparse may take " + str(plain["grparse"]["mem_limit"]) + " bytes")
if not plain["grparse"].get("gpus"):
    bad.append("grparse does not ask for the GPU")
if plain["asr"]["image"] != "pipestreamai/grpc-asr:9.9.9-cpu":
    bad.append("asr runs " + plain["asr"]["image"])
for services in plain, server:
    # A server named here goes along with every call and wins over
    # ENRICH_VLM_URL, and its calls carry no key.
    if services["grparse"]["environment"]["GRPARSE_ENRICH_VLM_ENDPOINT"]:
        bad.append("grparse names a vision model server of its own")
# enrich stops at startup when it has neither a server nor an origin a request
# may name, and nobody has to export ENRICH_VLM_URL.
if plain["enrich"]["environment"]["ENRICH_VLM_URL"]:
    bad.append("enrich has a server nobody named")
if not plain["enrich"]["environment"]["ENRICH_VLM_ENDPOINT_ALLOWLIST"]:
    bad.append("enrich does not start without ENRICH_VLM_URL")
for service, name, value in (("enrich", "ENRICH_VLM_URL", "http://pc.example:8081"),
                             ("enrich", "ENRICH_VLM_API_KEY", "k"),
                             ("vlm-convert", "GRPC_VLM_ENDPOINT", "http://pages.example:8082"),
                             ("vlm-convert", "GRPC_VLM_API_KEY", "v")):
    if server[service]["environment"].get(name) != value:
        bad.append(f"{service} does not get {name}")
for line in bad:
    print("  " + line, file=sys.stderr)
sys.exit(1 if bad else 0)
PY
echo "single-compose-test: OK (config only; no containers, images, or machine tests run)"
