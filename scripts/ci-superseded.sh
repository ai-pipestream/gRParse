#!/bin/sh
# Says whether a newer commit is on main than the one a CI run is for, as
# "superseded=true" or "superseded=false" for $GITHUB_OUTPUT.
#
# Forgejo runs the main pushes one after the other, and its three image legs
# share the one `heavy` runner with every other repository. After a burst of
# merges each waiting run built the whole image set, hours after a newer
# commit had replaced it. A run that starts and is no longer the newest
# leaves the cuda and openvino images to the run of the newest commit, which
# holds its changes. cpu-image runs the tests of every commit, and does not
# wait for this answer. When main cannot be read, the run builds them all.
#
#   sh scripts/ci-superseded.sh <commit>
set -eu

commit="${1:?commit}"
tip=$(git ls-remote origin refs/heads/main | cut -f1)
if [ -z "$tip" ]; then
  echo "::warning::ci-superseded: cannot read main from origin; building the images" >&2
  echo "superseded=false"
elif [ "$tip" = "$commit" ]; then
  echo "superseded=false"
else
  echo "ci-superseded: main is at $tip, past $commit" >&2
  echo "superseded=true"
fi
