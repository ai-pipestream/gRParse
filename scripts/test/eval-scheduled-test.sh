#!/usr/bin/env bash
# scripts/eval-scheduled.sh and eval-pin-images.sh --dry-run: what a
# scheduled host run would do, without docker, a corpus or systemd.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
script="$root/scripts/eval-scheduled.sh"

fail() { echo "eval-scheduled-test: $*" >&2; exit 1; }

pins=$("$root/scripts/eval-pin-images.sh" --flavor openvino --tag 0.4.0 --dry-run)
grep -q '^grparse=pipestreamai/grparse@sha256:' <<<"$pins" || fail "grparse not pinned: $pins"
grep -q '^enrich=pipestreamai/grpc-enrich@sha256:' <<<"$pins" || fail "enrich not pinned"
grep -q 'tag 0.4.0, flavor openvino' <<<"$pins" || fail "pin header wrong"
if "$root/scripts/eval-pin-images.sh" --flavor gpu --dry-run >/dev/null 2>&1; then fail "bad flavor pinned"; fi

out=$(EVAL_SYSTEMCTL="echo systemctl" EVAL_RESULTS_DIR=/r "$script" --host krick-1 --suites "smoke acm-formula" --dry-run 2>&1)
grep -q 'systemctl stop forgejo-runner.service' <<<"$out" || fail "runner not paused: $out"
grep -q 'systemctl start forgejo-runner.service' <<<"$out" || fail "runner not resumed"
grep -q -- '--flavor openvino' <<<"$out" || fail "host flavor not used"
grep -q -- 'eval-pin-images.sh --tag latest --flavor openvino' <<<"$out" || fail "images not pinned"
grep -q -- '- acm-formula exit 0' <<<"$out" || fail "summary missing"

out=$(EVAL_RESULTS_DIR=/r "$script" --host krick --suites smoke --images-file /dev/null --dry-run 2>&1)
if grep -q 'eval-pin-images' <<<"$out"; then fail "--images-file still pinned"; fi
if grep -q 'systemctl' <<<"$out"; then fail "krick paused units it has none of"; fi

out=$(EVAL_ISO_WEEK=47 "$script" --host krick --biweekly --dry-run 2>&1)
grep -q 'odd: the biweekly run skips it' <<<"$out" || fail "odd week ran"
out=$(EVAL_ISO_WEEK=08 EVAL_RESULTS_DIR=/r "$script" --host krick --biweekly --suites smoke --images-file /dev/null --dry-run 2>&1)
grep -q -- '- smoke exit 0' <<<"$out" || fail "even week (08, octal-looking) skipped"
wf="$root/scripts/eval-workflow.sh"
out=$(EVENT=push REF_NAME=v0.4.0 EVAL_DRY_RUN=1 EVAL_RESULTS_DIR=/r EVAL_ISO_WEEK=08 sh "$wf" krick 2>&1)
grep -q -- 'eval-pin-images.sh --tag 0.4.0 --flavor cuda' <<<"$out" || fail "tag push did not pin the release: $out"
out=$(EVENT=schedule EVAL_DRY_RUN=1 EVAL_ISO_WEEK=47 sh "$wf" krick 2>&1)
grep -q 'biweekly run skips it' <<<"$out" || fail "schedule not biweekly"
out=$(EVENT=workflow_dispatch IN_IMAGES="grparse=pipestreamai/grparse@sha256:abc" IN_SUITES=smoke EVAL_DRY_RUN=1 \
  EVAL_RESULTS_DIR=/r sh "$wf" krick 2>&1)
if grep -q 'eval-pin-images' <<<"$out"; then fail "dispatch images still pinned"; fi
grep -q 'grparse=pipestreamai/grparse@sha256:abc' <<<"$out" || fail "dispatch images not used"
if EVENT=push REF_NAME=main sh "$wf" krick >/dev/null 2>&1; then fail "non-tag push ran"; fi
out=$(EVAL_SYSTEMCTL="echo systemctl" EVAL_RESULTS_DIR=/r "$script" --host krick-1 --suites vlm --images-file /dev/null --dry-run 2>&1)
grep -q -- 'vlm/run.py --corpus /mnt/nas-eval/vlm/v1 --host krick-1 --results /r --convert-url http://127.0.0.1:28059/v1/convert --converter-commit e8a4a2c' <<<"$out" \
  || fail "vlm suite not driven: $out"
if "$script" --host nowhere --dry-run >/dev/null 2>&1; then fail "unknown host passed"; fi
echo "eval-scheduled-test: OK"
