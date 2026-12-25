#!/bin/sh
# Pins scripts/ci-superseded.sh and the image legs that ask for its answer.
# Run from the repo root.
set -eu

script="$PWD/scripts/ci-superseded.sh"
ci="$PWD/.github/workflows/ci.yml"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0

expect() {
  want=$1
  got=$(sh "$script" "$2" 2>/dev/null) || got="exit $?"
  if [ "$got" != "$want" ]; then
    echo "FAIL: commit $2 gave '$got', want '$want'" >&2
    fail=1
  fi
}

commit() {
  git -C "$tmp/work" -c user.name=ci -c user.email=ci@localhost \
    commit -q --allow-empty -m "$1"
}

git init -q --bare "$tmp/origin"
git init -q -b main "$tmp/work"
git -C "$tmp/work" remote add origin "$tmp/origin"
commit one
first=$(git -C "$tmp/work" rev-parse HEAD)
cd "$tmp/work"

# With no main to compare with, the images are built.
expect superseded=false "$first"

git push -q origin main
expect superseded=false "$first"

# A commit on another branch does not replace anything.
git checkout -q -b topic
commit topic
git push -q origin topic
expect superseded=false "$first"

git checkout -q main
commit two
git push -q origin main
expect superseded=true "$first"
expect superseded=false "$(git rev-parse HEAD)"

# The two device images ask. cpu-image and the light jobs run for every commit.
asking=$(awk '/^  [a-z0-9-]+:$/ { job = $1 }
  /needs\.changes\.outputs\.superseded != .true./ { print job }' "$ci" | sort | tr '\n' ' ')
if [ "$asking" != "cuda-image: openvino-image: " ]; then
  echo "FAIL: the jobs that ask are '$asking'" >&2
  fail=1
fi

[ "$fail" -eq 0 ] && echo "ci-superseded-test: ok"
exit "$fail"
