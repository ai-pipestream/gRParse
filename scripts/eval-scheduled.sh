#!/usr/bin/env bash
# Every suite a host runs, on images pinned at the start: the body of the
# scheduled, tag and dispatch eval runs (.github/workflows/eval.yml).
#
#   scripts/eval-scheduled.sh --host krick                      # :latest, pinned now
#   scripts/eval-scheduled.sh --host krick --tag 0.4.0          # a release's images
#   scripts/eval-scheduled.sh --host krick-1 --suites "smoke" --images-file F
#   scripts/eval-scheduled.sh --host krick --biweekly           # skips odd ISO weeks
#
# Reads eval/suites/hosts/<host>.conf (flavor, suites, formula VLM, systemd
# units to pause). Pins every image with scripts/eval-pin-images.sh unless
# --images-file names a pinned list, stops EVAL_PAUSE_UNITS for the window
# and starts them again on every exit path, then runs scripts/eval-suite.sh
# per suite against its baseline. Every suite runs even when an earlier one
# fails; the report lists each suite's exit code.
#
# Options:
#   --host H            a host with eval/suites/hosts/H.conf; required
#   --tag TAG           image tag to pin (default latest)
#   --images-file F     use this pinned list instead of pinning
#   --suites "A B"      override the host's suite list
#   --biweekly          exit 0 without running in an odd ISO week
#   --target-metric M   passed to every suite (judging a change)
#   --report F          write the per-suite summary here (default stdout only)
#   --dry-run           print what would run
#
# Environment: EVAL_RESULTS_DIR, EVAL_PASSWORDS_FILE and EVAL_CORPUS_ROOT as
# for eval-suite.sh; EVAL_SYSTEMCTL (default "sudo -n systemctl") pauses the
# units.
#
# Exit code: 0 every suite passed (or no baseline yet), 1 a suite failed its
# comparison, 2 a suite could not be compared or a step failed.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

host=
tag=${STACK_TAG:-latest}
images_file=
suites=
biweekly=0
target_metric=
report=
dry_run=0
while [ $# -gt 0 ]; do
  case "$1" in
    --host) host=$2; shift 2 ;;
    --tag) tag=$2; shift 2 ;;
    --images-file) images_file=$2; shift 2 ;;
    --suites) suites=$2; shift 2 ;;
    --biweekly) biweekly=1; shift ;;
    --target-metric) target_metric=$2; shift 2 ;;
    --report) report=$2; shift 2 ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) sed -n '2,32p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "eval-scheduled: unknown argument $1" >&2; exit 2 ;;
  esac
done
case "$host" in ''|*[!A-Za-z0-9._-]*) echo "eval-scheduled: --host must be a plain label" >&2; exit 2 ;; esac
conf=eval/suites/hosts/$host.conf
if [ ! -f "$conf" ]; then echo "eval-scheduled: no $conf" >&2; exit 2; fi
EVAL_PAUSE_UNITS=
# shellcheck source=/dev/null
. "$conf"
suites=${suites:-$EVAL_SUITES}

if [ "$biweekly" = 1 ]; then
  week=${EVAL_ISO_WEEK:-$(date -u +%V)}
  if [ $((10#$week % 2)) = 1 ]; then
    echo "[eval-scheduled] ISO week $week is odd: the biweekly run skips it"
    exit 0
  fi
fi

run() {
  echo "[eval-scheduled] $*" >&2
  if [ "$dry_run" = 0 ]; then "$@"; fi
}
read -r -a systemctl <<<"${EVAL_SYSTEMCTL:-sudo -n systemctl}"
resume() {
  if [ -n "$EVAL_PAUSE_UNITS" ]; then
    # shellcheck disable=SC2086
    run "${systemctl[@]}" start $EVAL_PAUSE_UNITS || echo "eval-scheduled: could not start $EVAL_PAUSE_UNITS again" >&2
  fi
  if [ -n "${pinned_tmp:-}" ]; then rm -f "$pinned_tmp"; fi
}
trap resume EXIT
# A cancelled job ends in a signal: exit through the EXIT trap so the units start again.
trap 'exit 143' TERM INT HUP

if [ -z "$images_file" ]; then
  pinned_tmp=$(mktemp "${TMPDIR:-/tmp}/eval-images.XXXXXX")
  images_file=$pinned_tmp
  pin=(scripts/eval-pin-images.sh --tag "$tag" --flavor "$EVAL_FLAVOR")
  if [ "$dry_run" = 1 ]; then pin+=(--dry-run); fi
  echo "[eval-scheduled] ${pin[*]}" >&2
  "${pin[@]}" >"$images_file"
fi

if [ -n "$EVAL_PAUSE_UNITS" ]; then
  # shellcheck disable=SC2086
  run "${systemctl[@]}" stop $EVAL_PAUSE_UNITS
fi

summary=()
worst=0
# The vlm suite runs the converter the host serves, not a gRParse stack.
vlm_suite() {
  local results=${EVAL_RESULTS_DIR:-/mnt/nas-eval-rw/history} corpus=${EVAL_CORPUS_ROOT:-/mnt/nas-eval}/vlm/v1 folder
  if [ -z "${EVAL_VLM_CONVERT_URL:-}" ]; then echo "eval-scheduled: $conf names no EVAL_VLM_CONVERT_URL" >&2; return 2; fi
  local cmd=(python3 eval/suites/vlm/run.py --corpus "$corpus" --host "$host" --results "$results"
             --convert-url "$EVAL_VLM_CONVERT_URL" --converter-commit "$EVAL_VLM_CONVERTER_COMMIT"
             --vlm-endpoint "${EVAL_VLM_ENDPOINT:-}" --vlm-model "${EVAL_VLM_MODEL:-}")
  if [ "$dry_run" = 1 ]; then echo "[eval-scheduled] ${cmd[*]}" >&2; return 0; fi
  folder=$("${cmd[@]}" | tail -n 1) || return 2
  if ! grep -q "^vlm	$host	" "$results/baselines.tsv" 2>/dev/null; then
    echo "[eval-scheduled] no vlm baseline for $host yet: $folder" >&2
    return 0
  fi
  python3 eval/suites/compare.py --results "$results" --suite vlm --host "$host" --run "$(basename "$folder")" \
    ${target_metric:+--target "$target_metric"}
}

for suite in $suites; do
  if [ "$suite" = vlm ]; then
    set +e
    vlm_suite
    status=$?
    set -e
    summary+=("vlm exit $status")
    if [ "$status" != 0 ] && [ "$status" -gt "$worst" ]; then worst=$status; fi
    continue
  fi
  args=(--suite "$suite" --host "$host" --flavor "$EVAL_FLAVOR" --images-file "$images_file" --models-image)
  if [ -n "$target_metric" ]; then args+=(--target-metric "$target_metric"); fi
  if [ "$suite" = acm-formula ]; then
    args+=(--env "grparse:GRPARSE_ENRICH_VLM_ENDPOINT=$EVAL_FORMULA_VLM"
           --env "grparse:GRPARSE_ENRICH_FORMULA_PROMPT=$EVAL_FORMULA_PROMPT"
           --env "grparse:GRPARSE_ENRICH_TIMEOUT_MS=120000"
           --env "enrich:ENRICH_VLM_URL=$EVAL_FORMULA_VLM"
           --env "enrich:ENRICH_VLM_ENDPOINT_ALLOWLIST=$EVAL_FORMULA_VLM"
           --env "enrich:ENRICH_VLM_MODEL=$EVAL_FORMULA_MODEL")
  fi
  if [ "$dry_run" = 1 ]; then args+=(--dry-run); fi
  set +e
  scripts/eval-suite.sh "${args[@]}"
  status=$?
  set -e
  summary+=("$suite exit $status")
  if [ "$status" != 0 ] && [ "$status" -gt "$worst" ]; then worst=$status; fi
done

{
  echo "# Eval on $host ($EVAL_FLAVOR, tag $tag)"
  echo
  for line in "${summary[@]}"; do echo "- $line"; done
  echo
  echo "Images:"
  sed 's/^/    /' "$images_file"
} | if [ -n "$report" ]; then tee "$report"; else cat; fi

if [ "$worst" -gt 2 ]; then worst=2; fi
exit "$worst"
