#!/usr/bin/env bash
# One entry point for a frozen-suite eval: parse, score, record, compare.
#
#   scripts/eval-suite.sh --suite acm-text --host krick --flavor cuda \
#       --image grparse=pipestreamai/grparse@sha256:...
#   scripts/eval-suite.sh --suite smoke --host krick --existing parse-stack --flavor cuda
#   scripts/eval-suite.sh --suite acm-table --host krick --dry-run
#
# 1. Checks the frozen corpus <corpus-root>/<suite>/v<version> against its
#    manifest (eval/suites/frozen.py verify).
# 2. Parses its docs/ through scripts/eval-corpus.sh (the stack from
#    published images, or --existing), keeping canonical JSON outputs;
#    acm-formula asks for formula enrichment and starts the enrich service.
# 3. Reads grparse_ort_ep_fallbacks_total from gRParse's /metrics before the
#    stack goes down (not measured when it cannot be read).
# 4. Scores the outputs with the suite's scorer (acm-text, acm-table,
#    acm-formula; smoke and realdata are judged on the parse checks alone).
# 5. Records <results>/runs/<suite>/<host>/<run id>/ (eval/suites/history.py):
#    run.json, report.md, files.tsv, parse/ and score/.
# 6. Compares with the baseline baselines.tsv names (eval/suites/compare.py).
#
# Options:
#   --suite NAME          smoke, realdata, acm-text, acm-table or acm-formula; required
#   --host LABEL          the machine the run is for (krick, krick-1, ...); required
#   --image SERVICE=REF   pin one service's image by digest (REF must contain
#                         @sha256:); repeatable
#   --images-file F       SERVICE=REF lines, the same rule; # comments allowed
#   --tag TAG             STACK_TAG for services not pinned (default latest);
#                         their digests are still recorded in run.json
#   --flavor F            cuda (default), cpu or openvino; a non-cpu run fails
#                         the comparison when CPU fallbacks are not 0
#   --existing PROJECT    evaluate a running compose project instead
#   --target HOST:PORT    gRParse to dial (with --existing)
#   --metrics-url URL     gRParse /metrics (default: the started stack's 9464)
#   --corpus-root DIR     frozen corpora (default /mnt/nas-eval, or EVAL_CORPUS_ROOT)
#   --version N           corpus version (default 1)
#   --results DIR         history root (default EVAL_RESULTS_DIR or /mnt/nas-eval-rw/history,
#                         read elsewhere at /mnt/nas-eval/history)
#   --baseline B          auto (baselines.tsv, default), none, or a run id
#   --target-metric M     judging a change: M must improve beyond its tolerance
#   --repeat N            parses per document (default 1; 2 for realdata)
#   --workers N           concurrent documents (default 4)
#   --models-image        fill /models from pipestreamai/grparse-models (pin it with
#                         --image models=...@sha256:) instead of ./models
#   --pdf-route R         cv: every PDF takes gRParse's layout path, pdf-inspector
#                         not started (default for acm-*, as the ACM reference
#                         runs were made); routed: text PDFs take the
#                         pdf-inspector fast path (default for smoke, realdata)
#   --env SERVICE:NAME=VALUE  set one environment variable on a started service
#                         (repeatable), e.g. enrich:ENRICH_VLM_MODEL=Qwen2.5-VL-7B-Instruct
#   --page-workers N      GRPARSE_PAGE_WORKERS for the started gRParse (a GPU
#                         shared with other jobs: 1 when free VRAM is under 8 GiB)
#   --passwords-file F    candidate document passwords, one per line (realdata;
#                         default EVAL_PASSWORDS_FILE); keep it outside the repo
#                         and the share, mode 600
#   --no-verify           skip rehashing the corpus (it is hashed when frozen)
#   --dry-run             print the commands and run nothing
#
# Exit code: compare.py's (0 pass, 1 a rule failed, 2 not comparable); 0
# with a notice when there is no baseline yet; 77 when the corpus is
# missing; 3 when another run is at work in the same place, whose stack is
# then left alone; anything else from a step that failed.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

usage() { sed -n '2,62p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

suite=
host=
images=()
tag=${STACK_TAG:-latest}
flavor=cuda
existing=
target=
metrics_url=
corpus_root=${EVAL_CORPUS_ROOT:-/mnt/nas-eval}
version=1
results=${EVAL_RESULTS_DIR:-/mnt/nas-eval-rw/history}
baseline=auto
target_metric=
repeat=
workers=4
page_workers=
extra_env=()
pdf_route=
models_image=0
passwords_file=${EVAL_PASSWORDS_FILE:-}
verify=1
dry_run=0

need() { [ $# -ge 2 ] || { echo "eval-suite: $1 needs a value" >&2; exit 2; }; }
add_image() {
  case "$1" in
    *=*@sha256:*) images+=("$1") ;;
    *) echo "eval-suite: image $1 is not SERVICE=REF@sha256:DIGEST" >&2; exit 2 ;;
  esac
}
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0 ;;
    --suite) need "$@"; suite=$2; shift 2 ;;
    --host) need "$@"; host=$2; shift 2 ;;
    --image) need "$@"; add_image "$2"; shift 2 ;;
    --images-file) need "$@"
      while IFS= read -r line || [ -n "$line" ]; do
        line=${line%%#*}; line=${line//[[:space:]]/}
        if [ -n "$line" ]; then add_image "$line"; fi
      done <"$2"
      shift 2 ;;
    --tag) need "$@"; tag=$2; shift 2 ;;
    --flavor) need "$@"; flavor=$2; shift 2 ;;
    --existing) need "$@"; existing=$2; shift 2 ;;
    --target) need "$@"; target=$2; shift 2 ;;
    --metrics-url) need "$@"; metrics_url=$2; shift 2 ;;
    --corpus-root) need "$@"; corpus_root=$2; shift 2 ;;
    --version) need "$@"; version=$2; shift 2 ;;
    --results) need "$@"; results=$2; shift 2 ;;
    --baseline) need "$@"; baseline=$2; shift 2 ;;
    --target-metric) need "$@"; target_metric=$2; shift 2 ;;
    --repeat) need "$@"; repeat=$2; shift 2 ;;
    --workers) need "$@"; workers=$2; shift 2 ;;
    --page-workers) need "$@"; page_workers=$2; shift 2 ;;
    --pdf-route) need "$@"; pdf_route=$2; shift 2 ;;
    --env) need "$@"
      case "$2" in
        [a-z]*:[A-Z_]*=*) spec=$2; name_value=${spec#*:}; extra_env+=("${spec%%:*}|${name_value%%=*}|${name_value#*=}") ;;
        *) echo "eval-suite: --env needs SERVICE:NAME=VALUE, got $2" >&2; exit 2 ;;
      esac
      shift 2 ;;
    --models-image) models_image=1; shift ;;
    --passwords-file) need "$@"; passwords_file=$2; shift 2 ;;
    --no-verify) verify=0; shift ;;
    --dry-run) dry_run=1; shift ;;
    *) echo "eval-suite: unknown argument $1 (see --help)" >&2; exit 2 ;;
  esac
done

if [ -z "$suite" ] || [ -z "$host" ]; then echo "eval-suite: --suite and --host are required" >&2; exit 2; fi
case "$host" in ''|*[!A-Za-z0-9._-]*) echo "eval-suite: --host must be a plain label" >&2; exit 2 ;; esac
case "$flavor" in cuda|cpu|openvino) ;; *) echo "eval-suite: --flavor must be cuda, cpu or openvino" >&2; exit 2 ;; esac
if [ -n "$existing" ] && [ ${#images[@]} -gt 0 ]; then
  echo "eval-suite: --image pins a stack this script starts; --existing runs what is already up" >&2; exit 2
fi
scorer=$(python3 eval/suites/stack.py scorer "$suite") || exit 2
corpus=$corpus_root/$suite/v$version
repeat=${repeat:-$([ "$suite" = realdata ] && echo 2 || echo 1)}

run() {
  echo "[eval-suite] $*" >&2
  if [ "$dry_run" = 0 ]; then "$@"; fi
}

if [ "$dry_run" = 0 ] && [ ! -f "$corpus/corpus.json" ]; then
  echo "eval-suite: no frozen corpus at $corpus" >&2
  exit 77
fi
if [ "$verify" = 1 ]; then run python3 eval/suites/frozen.py verify "$corpus"; fi

work=$results/work/$suite-$host-$(date -u +%Y%m%dT%H%M%SZ)
project=${EVAL_PROJECT:-grparse-eval}
corpus_args=(--corpus "$corpus/docs" --out "$work" --label parse --baseline none
             --repeat "$repeat" --workers "$workers" --flavor "$flavor" --tag "$tag")
for spec in ${images[@]+"${images[@]}"}; do corpus_args+=(--image "$spec"); done
if [ -n "$existing" ]; then
  corpus_args+=(--existing "$existing")
  project=$existing
else
  corpus_args+=(--keep)
fi
if [ -n "$target" ]; then corpus_args+=(--target "$target"); fi
if [ "$models_image" = 1 ]; then corpus_args+=(--models-image); fi
case "${pdf_route:=$(case "$suite" in acm-*) echo cv ;; *) echo routed ;; esac)}" in
  cv|routed) ;;
  *) echo "eval-suite: --pdf-route must be cv or routed" >&2; exit 2 ;;
esac
# Environment set on started services, one SERVICE|NAME|VALUE entry each.
stack_env=(${extra_env[@]+"${extra_env[@]}"})
if [ -n "$page_workers" ]; then
  case "$page_workers" in ''|*[!0-9]*|0) echo "eval-suite: --page-workers must be a positive integer" >&2; exit 2 ;; esac
  stack_env+=("grparse|GRPARSE_PAGE_WORKERS|$page_workers")
fi
# An empty target means no pdf-inspector collector: every PDF goes the layout path.
if [ "$pdf_route" = cv ]; then stack_env+=("grparse|GRPARSE_PDF_TARGET|"); fi
if [ ${#stack_env[@]} -gt 0 ]; then
  if [ -n "$existing" ]; then
    echo "eval-suite: --env, --page-workers and --pdf-route cv set the stack this script starts; not with --existing" >&2
    exit 2
  fi
  if [ "$dry_run" = 0 ]; then
    mkdir -p "$work"
    # Single-quoted YAML scalars, their own quotes doubled.
    {
      printf 'services:\n'
      for service in $(printf '%s\n' "${stack_env[@]}" | cut -d'|' -f1 | sort -u); do
        printf '  %s:\n    environment:\n' "$service"
        for entry in "${stack_env[@]}"; do
          [ "${entry%%|*}" = "$service" ] || continue
          rest=${entry#*|}
          value=${rest#*|}
          printf "      %s: '%s'\n" "${rest%%|*}" "${value//\'/\'\'}"
        done
      done
    } >"$work/stack-env.yaml"
  fi
  corpus_args+=(--compose-file "$work/stack-env.yaml")
fi
if [ -n "$passwords_file" ]; then
  if [ "$dry_run" = 0 ] && [ ! -r "$passwords_file" ]; then echo "eval-suite: cannot read $passwords_file" >&2; exit 2; fi
  corpus_args+=(--passwords-file "$passwords_file")
fi
passthrough=()
services=${EVAL_SERVICES:-grparse lol-html libreoffice pdfium pdf-inspector epub xml markup ebcdic email calamine fastwarc}
if [ "$pdf_route" = cv ]; then services=$(printf '%s\n' $services | grep -vx pdf-inspector | tr '\n' ' '); fi
if [ "$suite" = acm-formula ]; then
  passthrough=(-- --formula-enrichment)
  services="$services enrich"
fi

stop_stack() {
  if [ -z "$existing" ]; then run docker compose -p "$project" down --remove-orphans || true; fi
}
trap stop_stack EXIT

set +e
export EVAL_SERVICES=$services
run scripts/eval-corpus.sh "${corpus_args[@]}" ${passthrough[@]+"${passthrough[@]}"}
status=$?
set -e
if [ "$dry_run" = 1 ]; then status=0; fi
if [ "$status" = 3 ]; then trap - EXIT; fi  # the stack can be the other run's too
if [ "$status" != 0 ] && [ "$status" != 1 ]; then
  echo "eval-suite: the parse step exited $status; nothing recorded" >&2
  exit "$status"
fi

fallbacks=
if [ -z "$metrics_url" ] && [ -z "$existing" ] && [ "$dry_run" = 0 ]; then
  # The eval overlay publishes only gRPC; /metrics is read on the
  # container's own address on the project network.
  cid=$(docker compose -p "$project" ps -q grparse 2>/dev/null || true)
  ip=
  if [ -n "$cid" ]; then
    ip=$(docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}} {{end}}' "$cid" | awk '{print $1}')
  fi
  if [ -n "$ip" ]; then metrics_url=http://$ip:9464/metrics; fi
fi
if [ -n "$metrics_url" ] && [ "$dry_run" = 0 ]; then
  fallbacks=$(python3 eval/suites/stack.py fallbacks "$metrics_url" || true)
fi
stop_stack
trap - EXIT

record_args=(--results "$results" --suite "$suite" --host "$host" --corpus "$corpus"
             --parse-run "$work/corpus/parse" --flavor "$flavor")
if [ -n "$fallbacks" ]; then record_args+=(--ep-fallbacks "$fallbacks"); fi
if [ -n "$scorer" ]; then
  run python3 eval/suites/stack.py candidates "$work/corpus/parse" "$work/candidates"
  run python3 "$scorer" --corpus "$corpus" --candidate "$work/candidates" --out "$work/score"
  record_args+=(--score-dir "$work/score")
fi

if [ "$dry_run" = 1 ]; then
  run python3 eval/suites/history.py record "${record_args[@]}"
  run python3 eval/suites/compare.py --results "$results" --suite "$suite" --host "$host" --run RUN_ID
  exit 0
fi
folder=$(python3 eval/suites/history.py record "${record_args[@]}")
run_id=$(basename "$folder")
echo "[eval-suite] recorded $folder" >&2

if [ "$baseline" = none ]; then exit 0; fi
compare_args=(--results "$results" --suite "$suite" --host "$host" --run "$run_id")
if [ "$baseline" != auto ]; then
  compare_args+=(--baseline "$baseline")
elif ! grep -q "^$suite	$host	" "$results/baselines.tsv" 2>/dev/null; then
  echo "[eval-suite] no baseline for $suite on $host yet; make this run one with:" >&2
  echo "  python3 eval/suites/history.py baseline --results $results --suite $suite --host $host --run $run_id --note '...'" >&2
  exit 0
fi
if [ -n "$target_metric" ]; then compare_args+=(--target "$target_metric"); fi
set +e
python3 eval/suites/compare.py "${compare_args[@]}"
status=$?
set -e
exit "$status"
