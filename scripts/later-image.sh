#!/usr/bin/env bash
# Says whether a public image name already holds the image of a later commit.
#
#   later-image.sh IMAGE COMMIT
#
#   IMAGE     a name in a registry, such as docker.io/pipestreamai/grparse:latest
#   COMMIT    the commit a run is about to publish under that name
#
# Prints the commit of the image the name holds when COMMIT comes before it in
# the history, and nothing when COMMIT may take the name: it is the same or a
# later one, or nothing can be compared, because the name is new or its image
# was built from a commit this clone does not have or does not say from which.
# A registry that does not answer is an error, not a new name.
#
# The publish workflows ask before they move a `latest`. A release tag
# publishes beside main and takes an hour, and somebody can start an old run
# again: either could put an older image back. The current directory has to be
# a clone with its history. The docker binary comes from PATH, so a test can
# stand in a fake one (scripts/test-publish-manifests.sh).
set -euo pipefail

[[ $# -eq 2 ]] || { echo "usage: later-image.sh IMAGE COMMIT" >&2; exit 64; }
name=$1
commit=$2

known() { git rev-parse --quiet --verify "$1^{commit}" >/dev/null; }

known "$commit" || {
  echo "this clone does not have the commit $commit the images were built from" >&2
  exit 1
}
# Without its history a clone cannot tell which of two commits is the later.
[[ $(git rev-parse --is-shallow-repository) == false ]] || {
  echo "this clone is a shallow one; check out with fetch-depth: 0" >&2
  exit 1
}

errors=$(mktemp)
trap 'rm -f "$errors"' EXIT
if ! image=$(docker buildx imagetools inspect "$name" --format '{{json .Image}}' 2>"$errors"); then
  [[ "$(<"$errors")" == *": not found"* ]] && exit 0
  cat "$errors" >&2
  exit 1
fi
# One image, or one per platform by name, all built from the same commit.
now=$(jq -r '[., .[]?] | map(objects | .config.Labels["org.opencontainers.image.revision"]? // empty) | first // empty' \
  <<<"$image")
[[ -n "$now" && "$now" != "$commit" ]] && known "$now" || exit 0

answer=0
git merge-base --is-ancestor "$commit" "$now" || answer=$?
case $answer in
  0) echo "$now" ;;
  1) ;;
  *)
    echo "git cannot compare $commit with $now, which $name was built from" >&2
    exit 1
    ;;
esac
