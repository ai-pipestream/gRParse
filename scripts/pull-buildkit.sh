#!/bin/sh
# Pulls the BuildKit image ahead of docker/setup-buildx-action and prints
# "image=<ref>" for $GITHUB_OUTPUT, naming the one that arrived; the action
# takes it as driver-opts image=<ref>.
#
#   sh scripts/pull-buildkit.sh >> "$GITHUB_OUTPUT"
#
# The action's own pull goes to Docker Hub only and gives up after five tries
# in about three minutes, which lost the openvino leg of run 50565984805
# (2026-12-20) to "dial tcp ...:443: i/o timeout". Here each round asks
# Google's Docker Hub mirror first and Docker Hub second, and the waits
# between rounds add up to about eight minutes.
#
# BUILDKIT_PULL_DELAYS: seconds to wait after each failed round (one round
# more than there are waits). BUILDKIT_PULL_CAP: most seconds for one pull.
set -eu

tag=moby/buildkit:buildx-stable-1
delays=${BUILDKIT_PULL_DELAYS-"15 30 60 120 240"}
cap=${BUILDKIT_PULL_CAP-120}

round=1
# The trailing "end" marks the last round, which is not followed by a wait.
for delay in $delays end; do
  for image in "mirror.gcr.io/$tag" "$tag"; do
    # stdout carries the answer alone; docker's progress goes to the log.
    if timeout "$cap" docker pull "$image" >&2; then
      echo "image=$image"
      exit 0
    fi
    echo "round $round: could not pull $image" >&2
  done
  if [ "$delay" != end ]; then
    echo "waiting ${delay}s before the next round" >&2
    sleep "$delay"
  fi
  round=$((round + 1))
done

echo "::error::could not pull $tag from mirror.gcr.io or Docker Hub" >&2
exit 1
