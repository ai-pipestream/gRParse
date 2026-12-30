#!/usr/bin/env bash
# compose.stack.turboembed.yaml names no default turboembed server (#380): a
# stack layered with it must not start with embeddings off because
# GRPARSE_TURBOEMBED_TARGET was left unset, so compose stops instead. It also
# names no local embedding backend, which gRParse would refuse beside the
# target.
#
#   scripts/test/stack-turboembed-test.sh [repo-root]
#
# The overlay is read as text, so the check runs inside the image builds,
# where there is no docker. Where `docker compose` exists the overlay is also
# rendered on the CUDA stack: unset must fail, a named target must render as
# named, and the optional settings, the default chunk engine among them, must
# render empty when unset. The last line says which checks ran.
set -euo pipefail

root=${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
overlay="$root/compose.stack.turboembed.yaml"
failed=0
fail() { echo "stack-turboembed: $*" >&2; failed=1; }

line=$(grep -E '^ +GRPARSE_TURBOEMBED_TARGET:' "$overlay" || true)
[ -n "$line" ] || fail "$overlay sets no GRPARSE_TURBOEMBED_TARGET"
case "$line" in
  *'${GRPARSE_TURBOEMBED_TARGET:?'*) ;;
  *) fail "$overlay must require GRPARSE_TURBOEMBED_TARGET (\${GRPARSE_TURBOEMBED_TARGET:?...}), not: $line" ;;
esac
# The default chunk engine is the deployment's choice, passed through and
# empty (the built-in chunker) when unset.
engine=$(grep -E '^ +GRPARSE_CHUNK_ENGINE:' "$overlay" || true)
case "$engine" in
  *'"${GRPARSE_CHUNK_ENGINE:-}"'*) ;;
  *) fail "$overlay must pass GRPARSE_CHUNK_ENGINE through with an empty default, not: $engine" ;;
esac
if grep -qE '^ +GRPARSE_EMBEDDING_BACKEND:' "$overlay"; then
  fail "$overlay must not set GRPARSE_EMBEDDING_BACKEND: the target selects the backend"
fi

rendered=no
if command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1 &&
   command -v python3 >/dev/null 2>&1; then
  rendered=yes
  files=(-f "$root/compose.stack.yaml" -f "$overlay")
  if (unset GRPARSE_TURBOEMBED_TARGET; docker compose "${files[@]}" config >/dev/null 2>&1); then
    fail "the overlay renders with GRPARSE_TURBOEMBED_TARGET unset"
  fi
  got=$( (unset GRPARSE_TURBOEMBED_MODEL GRPARSE_TURBOEMBED_DEVICE GRPARSE_CHUNK_ENGINE
          GRPARSE_TURBOEMBED_TARGET=turbo.example:8081 docker compose "${files[@]}" config --format json) |
        python3 -c '
import json, sys
env = json.load(sys.stdin)["services"]["grparse"]["environment"]
print(env["GRPARSE_TURBOEMBED_TARGET"], repr(env["GRPARSE_TURBOEMBED_MODEL"]),
      repr(env["GRPARSE_TURBOEMBED_DEVICE"]), repr(env["GRPARSE_CHUNK_ENGINE"]),
      "GRPARSE_EMBEDDING_BACKEND" in env)') ||
    fail "the overlay does not render with a named target"
  want="turbo.example:8081 '' '' '' False"
  [ "$got" = "$want" ] || fail "a named target renders as: $got (want: $want)"
fi

[ "$failed" = 0 ] || exit 1
echo "stack-turboembed-test: OK (text checks; rendered checks: $rendered)"
