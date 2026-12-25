#!/usr/bin/env bash
# scripts/eval-corpus.sh --dry-run: the compose and runner commands it would
# issue, without docker or a corpus.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
script="$root/scripts/eval-corpus.sh"

fail() { echo "eval-corpus-test: $*" >&2; exit 1; }

out=$("$script" --corpus /corpus --flavor cpu --models-image --grparse-image local:1 \
  --grparse-commit abc123 --label L --dry-run 2>&1)
grep -q -- '-p grparse-eval -f compose.stack.yaml -f compose.stack.cpu.yaml -f compose.stack.models.yaml -f eval/corpus/compose.eval.yaml' <<<"$out" \
  || fail "compose files wrong: $out"
grep -q -- 'up -d --no-build --pull always grparse ' <<<"$out" || fail "up line wrong"
grep -q -- '--compose-project grparse-eval' <<<"$out" || fail "run.py not told the project"
grep -q -- '--target localhost:50151' <<<"$out" || fail "default target wrong"
grep -q -- '--repeat 2' <<<"$out" || fail "battery repeat missing"
grep -q -- '--grparse-commit abc123' <<<"$out" || fail "commit not passed"
grep -q -- '--baseline-auto' <<<"$out" || fail "auto baseline missing"
grep -q -- ' down --remove-orphans' <<<"$out" || fail "stack not torn down"

out=$("$script" --corpus /corpus --existing parse-stack --baseline none --label L --dry-run 2>&1)
if grep -q 'docker compose' <<<"$out"; then fail "--existing started a stack"; fi
grep -q -- '--target localhost:50051' <<<"$out" || fail "existing target wrong"
grep -q -- '--compose-project parse-stack' <<<"$out" || fail "existing project not recorded"
if grep -q -- '--baseline-auto' <<<"$out"; then fail "--baseline none still compared"; fi

if "$script" --flavor cpu --dry-run >/dev/null 2>&1; then fail "missing --corpus passed"; fi
if "$script" --corpus /c --flavor gpu --dry-run >/dev/null 2>&1; then fail "bad flavor passed"; fi
out=$("$script" --corpus /corpus --image grparse=pipestreamai/grparse@sha256:abc --image enrich=e@sha256:def \
  --label L --dry-run 2>&1)
grep -q -- 'eval-corpus-override' <<<"$out" || fail "--image wrote no override file"
if "$script" --corpus /c --image =x --dry-run >/dev/null 2>&1; then fail "--image without a service passed"; fi
if "$script" --corpus /c --image grparse --dry-run >/dev/null 2>&1; then fail "--image without a reference passed"; fi
out=$("$script" --corpus /corpus --compose-file /tmp/extra.yaml --label L --dry-run 2>&1)
grep -q -- '-f eval/corpus/compose.eval.yaml -f /tmp/extra.yaml' <<<"$out" || fail "--compose-file not applied last"

# The real thing with a stand-in for docker and for the evaluation, which ends as FAKE_EXIT says.  The stack goes
# down after a run, but not when another run was found at work in the same place: that one is using it.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/corpus" "$work/bin"
printf '#!/bin/sh\necho "$*" >>"%s/docker.log"\n' "$work" >"$work/bin/docker"
printf '#!/bin/sh\nexit "$FAKE_EXIT"\n' >"$work/bin/evaluate"
chmod +x "$work/bin/docker" "$work/bin/evaluate"
for code in 3 77; do
  : >"$work/docker.log"
  got=0
  FAKE_EXIT=$code EVAL_PYTHON="$work/bin/evaluate" PATH="$work/bin:$PATH" "$script" --corpus "$work/corpus" \
    --out "$work/out" --label L --flavor cpu >"$work/log" 2>&1 || got=$?
  [ "$got" = "$code" ] || fail "run.py's exit code $code became $got: $(cat "$work/log")"
  grep -q -- ' up -d ' "$work/docker.log" || fail "the stack was not started: $(cat "$work/log")"
  downs=$(grep -c -- ' down --remove-orphans' "$work/docker.log" || true)
  if [ "$code" = 3 ]; then
    [ "$downs" = 0 ] || fail "the stack another run is using was stopped"
    grep -q 'project grparse-eval is left running' "$work/log" || fail "nothing said of the stack: $(cat "$work/log")"
  else
    [ "$downs" = 1 ] || fail "the stack was not stopped after exit code $code"
  fi
done
echo "eval-corpus-test: OK"
