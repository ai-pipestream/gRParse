#!/usr/bin/env bash
# compose.stack.embeddings.yaml names no default embedding backend (#395): a
# GPU stack must not run the embedding model on the CPU because
# GRPARSE_EMBEDDING_BACKEND was left unset, so compose stops instead.
#
#   scripts/test/stack-embeddings-backend-test.sh [repo-root]
#
# The overlay is read as text, so the check runs inside the image builds,
# where there is no docker. Where `docker compose` exists the overlay is also
# rendered on the CUDA stack: unset must fail, a named backend must render as
# named. The last line says which checks ran.
set -euo pipefail

root=${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
overlay="$root/compose.stack.embeddings.yaml"
failed=0
fail() { echo "stack-embeddings-backend: $*" >&2; failed=1; }

line=$(grep -E '^ +GRPARSE_EMBEDDING_BACKEND:' "$overlay" || true)
[ -n "$line" ] || fail "$overlay sets no GRPARSE_EMBEDDING_BACKEND"
case "$line" in
  *'${GRPARSE_EMBEDDING_BACKEND:?'*) ;;
  *) fail "$overlay must require GRPARSE_EMBEDDING_BACKEND (\${GRPARSE_EMBEDDING_BACKEND:?...}), not: $line" ;;
esac

rendered=no
if command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1 &&
   command -v python3 >/dev/null 2>&1; then
  rendered=yes
  files=(-f "$root/compose.stack.yaml" -f "$overlay")
  if (unset GRPARSE_EMBEDDING_BACKEND; docker compose "${files[@]}" config >/dev/null 2>&1); then
    fail "the overlay renders with GRPARSE_EMBEDDING_BACKEND unset"
  fi
  for backend in tensorrt openvino cpu; do
    got=$(GRPARSE_EMBEDDING_BACKEND=$backend docker compose "${files[@]}" config --format json |
          python3 -c 'import json, sys; print(json.load(sys.stdin)["services"]["grparse"]["environment"]["GRPARSE_EMBEDDING_BACKEND"])') ||
      { fail "the overlay does not render with GRPARSE_EMBEDDING_BACKEND=$backend"; continue; }
    [ "$got" = "$backend" ] || fail "GRPARSE_EMBEDDING_BACKEND=$backend renders as '$got'"
  done
fi

[ "$failed" = 0 ] || exit 1
echo "stack-embeddings-backend-test: OK (text checks; rendered checks: $rendered)"
