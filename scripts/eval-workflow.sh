#!/usr/bin/env sh
# The eval workflow's one step (.github/workflows/eval.yml): turn the event
# into scripts/eval-scheduled.sh arguments for one host.
#
#   EVENT=schedule sh scripts/eval-workflow.sh krick
#   EVENT=push REF_NAME=v0.4.0 sh scripts/eval-workflow.sh krick-1
#   EVENT=workflow_dispatch IN_IMAGES="grparse=...@sha256:..." IN_SUITES="smoke" sh scripts/eval-workflow.sh krick
#
# schedule: --biweekly on the :latest images; push of a v* tag: that
# release's images (the tag without the v); workflow_dispatch: IN_IMAGES
# (pinned lines) or IN_TAG, IN_SUITES, IN_TARGET. EVAL_DRY_RUN=1 passes
# --dry-run through. The exit code is eval-scheduled.sh's.
set -eu

host=${1:?host}
root=$(cd "$(dirname "$0")/.." && pwd)
set -- --host "$host"

case "${EVENT:-}" in
  schedule) set -- "$@" --biweekly ;;
  push)
    case "${REF_NAME:-}" in
      v*) set -- "$@" --tag "${REF_NAME#v}" ;;
      *) echo "eval-workflow: push of ${REF_NAME:-?} is not a v* tag" >&2; exit 2 ;;
    esac ;;
  workflow_dispatch)
    if [ -n "${IN_IMAGES:-}" ]; then
      images=$(mktemp "${TMPDIR:-/tmp}/eval-dispatch-images.XXXXXX")
      printf '%s\n' "$IN_IMAGES" >"$images"
      set -- "$@" --images-file "$images"
    elif [ -n "${IN_TAG:-}" ]; then
      set -- "$@" --tag "$IN_TAG"
    fi
    if [ -n "${IN_SUITES:-}" ]; then set -- "$@" --suites "$IN_SUITES"; fi
    if [ -n "${IN_TARGET:-}" ]; then set -- "$@" --target-metric "$IN_TARGET"; fi ;;
  *) echo "eval-workflow: unknown event ${EVENT:-unset}" >&2; exit 2 ;;
esac
if [ "${EVAL_DRY_RUN:-0}" = 1 ]; then set -- "$@" --dry-run; fi

exec "$root/scripts/eval-scheduled.sh" "$@"
