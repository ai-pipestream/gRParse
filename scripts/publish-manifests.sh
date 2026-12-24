#!/usr/bin/env bash
# Turns the per-platform images a publish run pushed by digest into the
# tagged manifest lists the public names point at, then proves the result.
#
# The publish workflow builds every platform leg with provenance and SBOM
# attestations and pushes it by digest only (no tag), boot-proofs that
# digest, and hands the digests that passed to this script. Nothing is
# visible under a public tag until this script names it, so the smoke gate
# always runs before publication and the attestations built into each leg
# travel into the manifest list untouched.
#
# Usage:
#   publish-manifests.sh --revision COMMIT --suffix SUFFIX --version VERSION \
#       --platforms linux/amd64[,linux/arm64] \
#       --repo REPO [--repo REPO ...] DIGEST...
#
#   COMMIT    the commit the digests were built from; the current directory
#             has to be a clone with its history
#   SUFFIX    the variant suffix, '' for the CUDA image, -cpu, -openvino
#   VERSION   the release version, or '' to publish only latest<SUFFIX>
#   REPO      a repository the digests were pushed to
#             (docker.io/pipestreamai/grparse, git.rokkon.com/...); each
#             repository gets its own manifest list from its own copies,
#             which is what `docker buildx imagetools create` requires
#   DIGEST    one sha256 per platform, in any order
#
# For each repository it runs `docker buildx imagetools create` with every
# tag the run owns (latest<SUFFIX>, and <VERSION><SUFFIX> when a version is
# given) over REPO@DIGEST sources, then inspects the published index and
# fails unless it lists exactly the requested platforms and carries one
# attestation manifest per platform. The docker binary comes from PATH, so a
# test can stand in a fake one (scripts/test-publish-manifests.sh).
#
# latest<SUFFIX> only moves forward. Pushes to main publish one after another,
# but a release tag has a line of its own and takes an hour, and somebody can
# rerun an old run: either could put an older image back under the name. So
# when the image it names now was built from a later commit than COMMIT, it
# stays, and the run only gives out its version.
set -euo pipefail

usage() {
  sed -n '2,/^set -euo/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' | head -n -1 >&2
  exit 64
}

revision=
suffix=
version=
platforms=
repos=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --revision) [[ $# -ge 2 ]] || usage; revision=$2; shift 2 ;;
    --suffix) [[ $# -ge 2 ]] || usage; suffix=$2; shift 2 ;;
    --version) [[ $# -ge 2 ]] || usage; version=$2; shift 2 ;;
    --platforms) [[ $# -ge 2 ]] || usage; platforms=$2; shift 2 ;;
    --repo) [[ $# -ge 2 ]] || usage; repos+=("$2"); shift 2 ;;
    --) shift; break ;;
    -*) usage ;;
    *) break ;;
  esac
done
[[ ${#repos[@]} -gt 0 && -n "$platforms" && -n "$revision" ]] || usage

# Every digest is normalised to the sha256:<hex> form the registry reference
# needs, whether it arrived that way or as the bare hex an artifact filename
# carries.
digests=()
for raw in "$@"; do
  hex=${raw#sha256:}
  if [[ ! "$hex" =~ ^[0-9a-f]{64}$ ]]; then
    echo "not a sha256 digest: '$raw'" >&2
    exit 1
  fi
  digests+=("sha256:$hex")
done

IFS=',' read -r -a expected_platforms <<<"$platforms"
if [[ ${#digests[@]} -ne ${#expected_platforms[@]} ]]; then
  echo "expected ${#expected_platforms[@]} digest(s) for platforms $platforms, got ${#digests[@]}:" >&2
  echo "a platform leg did not pass its build and smoke gate, so nothing is tagged" >&2
  exit 1
fi

git rev-parse --quiet --verify "${revision}^{commit}" >/dev/null || {
  echo "this clone does not have the commit $revision the images were built from" >&2
  exit 1
}
# Without its history a clone cannot tell which of two commits is the later.
[[ $(git rev-parse --is-shallow-repository) == false ]] || {
  echo "this clone is a shallow one; check out with fetch-depth: 0" >&2
  exit 1
}

# The commit the image under a tag was built from, from its revision label;
# empty when nothing has the tag yet or the image has no such label.
published_revision() {
  local ref=$1 image errors
  errors=$(mktemp)
  if ! image=$(docker buildx imagetools inspect "$ref" --format '{{json .Image}}' 2>"$errors"); then
    if [[ "$(<"$errors")" != *": not found"* ]]; then
      cat "$errors" >&2
      rm -f "$errors"
      return 1
    fi
    image='{}'
  fi
  rm -f "$errors"
  # One image, or one per platform by name, all built from the same commit.
  jq -r '[., .[]?] | map(objects | .config.Labels["org.opencontainers.image.revision"]? // empty) | first // empty' \
    <<<"$image"
}

# Sets `tags` to what this run may name in a repository.
choose_tags() {
  local ref="$1:latest${suffix}" now
  tags=()
  now=$(published_revision "$ref")
  if [[ -n "$now" && "$now" != "$revision" ]] &&
    git rev-parse --quiet --verify "${now}^{commit}" >/dev/null &&
    git merge-base --is-ancestor "$revision" "$now"; then
    echo "== publish: $ref stays at $now, which is later than $revision"
  else
    tags+=("latest${suffix}")
  fi
  [[ -z "$version" ]] || tags+=("${version}${suffix}")
}

create_manifest_list() {
  local repo=$1 tag args=() sources=()
  for tag in "${tags[@]}"; do
    args+=(-t "${repo}:${tag}")
  done
  local digest
  for digest in "${digests[@]}"; do
    sources+=("${repo}@${digest}")
  done
  echo "== publish: ${args[*]} <- ${sources[*]}"
  docker buildx imagetools create "${args[@]}" "${sources[@]}"
}

# The platforms an index lists, one per line, attestation manifests
# excluded (BuildKit marks those unknown/unknown).
index_platforms() {
  jq -r '.manifests[] | select(.platform.os != "unknown")
         | "\(.platform.os)/\(.platform.architecture)"' | sort -u
}

attestation_count() {
  jq -r '[.manifests[] | select(.platform.os == "unknown")] | length'
}

verify_tag() {
  local ref=$1 index actual expected
  index=$(docker buildx imagetools inspect --raw "$ref")
  actual=$(index_platforms <<<"$index")
  expected=$(printf '%s\n' "${expected_platforms[@]}" | sort -u)
  if [[ "$actual" != "$expected" ]]; then
    echo "$ref lists platforms [$(tr '\n' ' ' <<<"$actual")] but the run built [$(tr '\n' ' ' <<<"$expected")]" >&2
    exit 1
  fi
  local attestations
  attestations=$(attestation_count <<<"$index")
  if [[ "$attestations" -ne ${#expected_platforms[@]} ]]; then
    echo "$ref carries $attestations attestation manifest(s) for ${#expected_platforms[@]} platform(s); provenance/SBOM did not attach" >&2
    exit 1
  fi
  echo "== publish: $ref ok, platforms [$(tr '\n' ' ' <<<"$actual")], $attestations attestation manifest(s)"
}

for repo in "${repos[@]}"; do
  choose_tags "$repo"
  [[ ${#tags[@]} -gt 0 ]] || continue
  create_manifest_list "$repo"
  for tag in "${tags[@]}"; do
    verify_tag "${repo}:${tag}"
  done
done
