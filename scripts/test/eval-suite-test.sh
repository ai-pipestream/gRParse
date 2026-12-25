#!/usr/bin/env bash
# scripts/eval-suite.sh --dry-run: the steps it would take, without docker,
# a corpus or a results folder.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
script="$root/scripts/eval-suite.sh"

fail() { echo "eval-suite-test: $*" >&2; exit 1; }

out=$("$script" --suite acm-formula --host krick --image grparse=pipestreamai/grparse@sha256:abc \
  --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- 'frozen.py verify /c/acm-formula/v1' <<<"$out" || fail "corpus not verified: $out"
grep -q -- '--corpus /c/acm-formula/v1/docs' <<<"$out" || fail "docs not parsed"
grep -q -- '--image grparse=pipestreamai/grparse@sha256:abc' <<<"$out" || fail "pinned image not passed"
grep -q -- '-- --formula-enrichment' <<<"$out" || fail "formula enrichment not requested"
grep -q -- 'acm_formula/run.py --corpus /c/acm-formula/v1' <<<"$out" || fail "scorer not run"
grep -q -- 'history.py record --results /r --suite acm-formula --host krick' <<<"$out" || fail "run not recorded"
grep -q -- 'compare.py --results /r' <<<"$out" || fail "no comparison"
grep -q -- 'down --remove-orphans' <<<"$out" || fail "stack not stopped"

out=$("$script" --suite smoke --host krick --existing parse-stack --no-verify --corpus-root /c --results /r --dry-run 2>&1)
if grep -q -- 'frozen.py verify' <<<"$out"; then fail "--no-verify still verified"; fi
if grep -q -- 'down --remove-orphans' <<<"$out"; then fail "--existing stack stopped"; fi
if grep -q -- 'stack.py candidates' <<<"$out"; then fail "smoke ran a scorer"; fi
grep -q -- '--existing parse-stack' <<<"$out" || fail "existing project not passed"

out=$("$script" --suite realdata --host krick --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- '--repeat 2' <<<"$out" || fail "realdata not parsed twice"

if "$script" --suite acm-text --host krick --image grparse=pipestreamai/grparse:latest --dry-run >/dev/null 2>&1; then
  fail "an image without a digest passed"
fi
if "$script" --suite nope --host krick --dry-run >/dev/null 2>&1; then fail "unknown suite passed"; fi
if "$script" --suite smoke --dry-run >/dev/null 2>&1; then fail "missing --host passed"; fi
if "$script" --suite smoke --host 'a b' --dry-run >/dev/null 2>&1; then fail "bad host label passed"; fi
out=$("$script" --suite smoke --host krick --page-workers 1 --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- '--compose-file /r/work/smoke-krick-.*/stack-env.yaml' <<<"$out" || fail "page workers overlay not passed"
if "$script" --suite smoke --host krick --page-workers 0 --dry-run >/dev/null 2>&1; then fail "--page-workers 0 passed"; fi
out=$("$script" --suite smoke --host krick --models-image --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- ' --models-image' <<<"$out" || fail "--models-image not passed"
out=$("$script" --suite acm-text --host krick --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- 'stack-env.yaml' <<<"$out" || fail "acm-text not on the cv route"
out=$("$script" --suite realdata --host krick --corpus-root /c --results /r --dry-run 2>&1)
if grep -q -- 'stack-env.yaml' <<<"$out"; then fail "realdata not on the routed path"; fi
if "$script" --suite acm-text --host krick --existing p --dry-run >/dev/null 2>&1; then fail "cv route with --existing passed"; fi
out=$("$script" --suite acm-text --host krick --existing p --pdf-route routed --corpus-root /c --results /r --dry-run 2>&1) \
  || fail "--pdf-route routed with --existing refused"
out=$("$script" --suite smoke --host krick --env enrich:ENRICH_VLM_MODEL=Qwen --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- 'stack-env.yaml' <<<"$out" || fail "--env overlay not passed"
if "$script" --suite smoke --host krick --env nonsense --dry-run >/dev/null 2>&1; then fail "bad --env passed"; fi
out=$(EVAL_PASSWORDS_FILE=/p "$script" --suite realdata --host krick --corpus-root /c --results /r --dry-run 2>&1)
grep -q -- '--passwords-file /p' <<<"$out" || fail "EVAL_PASSWORDS_FILE not passed"

# The real thing with a stand-in for docker and for the evaluation, which ends as FAKE_EXIT says: the stack goes down,
# but not when another run was found at work in the same place.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/corpus/smoke/v1/docs" "$work/bin"
echo '{}' >"$work/corpus/smoke/v1/corpus.json"
printf '#!/bin/sh\necho "$*" >>"%s/docker.log"\n' "$work" >"$work/bin/docker"
printf '#!/bin/sh\nexit "$FAKE_EXIT"\n' >"$work/bin/evaluate"
chmod +x "$work/bin/docker" "$work/bin/evaluate"
for code in 3 77; do
  : >"$work/docker.log"
  got=0
  FAKE_EXIT=$code EVAL_PYTHON="$work/bin/evaluate" PATH="$work/bin:$PATH" "$script" --suite smoke --host krick \
    --flavor cpu --corpus-root "$work/corpus" --results "$work/results" --no-verify >"$work/log" 2>&1 || got=$?
  [ "$got" = "$code" ] || fail "the evaluation's exit code $code became $got: $(cat "$work/log")"
  grep -q -- ' up -d ' "$work/docker.log" || fail "the stack was not started: $(cat "$work/log")"
  downs=$(grep -c -- ' down --remove-orphans' "$work/docker.log" || true)
  want=1
  if [ "$code" = 3 ]; then want=0; fi
  [ "$downs" = "$want" ] || fail "exit code $code stopped the stack $downs times, not $want"
done
echo "eval-suite-test: OK"
