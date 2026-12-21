#!/bin/sh
# Creates the Buildx builder the publish workflows build with, pulling its BuildKit
# image from Google's Docker Hub mirror or Docker Hub.
#
#   sh scripts/setup-buildkit.sh
#
# This stands in for docker/setup-buildx-action, whose own "docker pull"
# fails the step even when the image is already on the runner. It gave up
# after five tries in about three minutes, which lost the openvino leg of run
# 50565984805 (2026-12-20) to "dial tcp ...:443: i/o timeout". Here each
# round asks the mirror first and Docker Hub second, the waits between rounds
# add up to about eight minutes, and "buildx inspect --bootstrap" boots from
# the local image if the registry stops answering after the pull.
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
    if timeout "$cap" docker pull "$image"; then
      docker buildx create --use --driver docker-container --driver-opt "image=$image"
      docker buildx inspect --bootstrap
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
