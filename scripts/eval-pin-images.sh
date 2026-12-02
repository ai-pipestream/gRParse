#!/usr/bin/env bash
# Pin every image a suite run starts to the digest a tag points at now.
#
#   scripts/eval-pin-images.sh [--tag TAG] [--flavor cuda|cpu|openvino] [--dry-run] > images.txt
#
# Prints one SERVICE=REF@sha256:DIGEST line per service, the --images-file
# format of scripts/eval-suite.sh: gRParse in the flavor's image
# (TAG, TAG-cpu or TAG-openvino), its models image, and every collector
# image a suite starts. Each reference is pulled and read back from the
# local image store, so the digest is the one this host will run. A
# reference that cannot be pulled stops the script (exit 1): a run never
# starts on images it could not pin.
set -euo pipefail

tag=${STACK_TAG:-latest}
flavor=cuda
dry_run=0
while [ $# -gt 0 ]; do
  case "$1" in
    --tag) tag=$2; shift 2 ;;
    --flavor) flavor=$2; shift 2 ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) sed -n '2,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "eval-pin-images: unknown argument $1" >&2; exit 2 ;;
  esac
done
case "$flavor" in
  cuda) grparse=pipestreamai/grparse:$tag ;;
  cpu|openvino) grparse=pipestreamai/grparse:$tag-$flavor ;;
  *) echo "eval-pin-images: --flavor must be cuda, cpu or openvino" >&2; exit 2 ;;
esac

refs=(
  "grparse=$grparse"
  "models=pipestreamai/grparse-models:$tag"
  "fastwarc=pipestreamai/fastwarc-grpc:$tag"
)
for service in lol-html libreoffice pdfium pdf-inspector epub xml markup ebcdic email calamine enrich; do
  refs+=("$service=pipestreamai/grpc-$service:$tag")
done

echo "# pinned $(date -u +%Y-%m-%dT%H:%M:%SZ) from tag $tag, flavor $flavor"
for spec in "${refs[@]}"; do
  service=${spec%%=*}
  ref=${spec#*=}
  if [ "$dry_run" = 1 ]; then
    echo "$service=${ref%%:*}@sha256:DRYRUN"
    continue
  fi
  if ! docker pull -q "$ref" >/dev/null; then
    echo "eval-pin-images: cannot pull $ref" >&2
    exit 1
  fi
  digest=$(docker image inspect "$ref" --format '{{range .RepoDigests}}{{println .}}{{end}}' | grep -m1 "^${ref%%:*}@" || true)
  if [ -z "$digest" ]; then
    echo "eval-pin-images: $ref has no registry digest" >&2
    exit 1
  fi
  echo "$service=$digest"
done
