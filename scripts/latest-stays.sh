#!/usr/bin/env bash
# Says whether a public image name has to stay where it is.
#
#   latest-stays.sh IMAGE COMMIT
#
#   IMAGE     a name in a registry, such as docker.io/pipestreamai/grparse:latest
#   COMMIT    the commit a run is about to publish under that name
#
# Prints why the name stays, and nothing when COMMIT may take it. It stays when
#
#   COMMIT is not on main, such as a tag somebody set on a branch, or
#   the image it names was built from a commit that comes after COMMIT. The
#     image says from which one in its revision label; an image with several
#     platforms is asked for each.
#
# So a commit on main takes a name nobody has yet, and one that holds anything
# else: an earlier commit, one beside main, one this clone does not know, or an
# image that names no commit. A registry that does not answer, or a git that cannot
# compare, is an error and no answer.
#
# The publish workflows ask before they move a `latest`. A release tag
# publishes beside main and takes an hour, and somebody can start an old run
# again: either could put an older image back. The current directory has to be
# a clone with its history, and origin the repository: the script fetches main,
# because actions/checkout sets it to the run's own commit in a run of main,
# and main may have moved on or dropped that commit. The docker binary comes
# from PATH, so a test can stand in a fake one
# (scripts/test-publish-manifests.sh).
set -euo pipefail

[[ $# -eq 2 ]] || { echo "usage: latest-stays.sh IMAGE COMMIT" >&2; exit 64; }
name=$1
commit=$2
main=refs/remotes/origin/main

known() { git rev-parse --quiet --verify "$1^{commit}" >/dev/null; }

# in_history_of B A: A is B or comes before it.
in_history_of() {
  local answer=0
  git merge-base --is-ancestor "$2" "$1" || answer=$?
  [[ $answer -le 1 ]] || { echo "git cannot compare $2 with $1" >&2; exit 1; }
  return "$answer"
}

known "$commit" || { echo "this clone does not have $commit" >&2; exit 1; }
commit=$(git rev-parse "$commit^{commit}")
# Without its history a clone cannot tell which of two commits is the later.
[[ $(git rev-parse --is-shallow-repository) == false ]] || {
  echo "this clone is a shallow one; check out with fetch-depth: 0" >&2
  exit 1
}

git fetch --quiet --no-tags origin "+refs/heads/main:$main"
if ! in_history_of "$main" "$commit"; then
  echo "$commit is not on main"
  exit 0
fi

errors=$(mktemp)
trap 'rm -f "$errors"' EXIT
if ! image=$(docker buildx imagetools inspect "$name" --format '{{json .Image}}' 2>"$errors"); then
  [[ "$(<"$errors")" == *": not found"* ]] && exit 0
  cat "$errors" >&2
  exit 1
fi
# One image, or one per platform by name.
revisions=$(jq -r '., .[]? | objects | .config?.Labels["org.opencontainers.image.revision"]? // empty' <<<"$image")

while IFS= read -r now; do
  if [[ -n "$now" && "$now" != "$commit" ]] && known "$now" && in_history_of "$now" "$commit"; then
    echo "its image is from $now, which comes after $commit"
    exit 0
  fi
done <<<"$revisions"
