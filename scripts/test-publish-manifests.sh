#!/usr/bin/env bash
# Exercises scripts/publish-manifests.sh, and scripts/latest-stays.sh through
# it, against a fake `docker` on PATH: no registry, no daemon. The fake records
# every invocation and answers `imagetools inspect --raw` with the index JSON
# the test chooses, so the cases below pin the tags the script creates, the
# sources it names, the gates it refuses to pass (missing leg, missing
# platform, missing attestation), and that `latest` never goes back to an older
# commit. Exit code is the verdict.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
script="$here/publish-manifests.sh"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

mkdir -p "$work/bin" "$work/tmp"
export TMPDIR="$work/tmp"
cat >"$work/bin/docker" <<'EOF'
#!/usr/bin/env bash
echo "$*" >>"$FAKE_DOCKER_LOG"
if [[ "$1 $2 $3 $4" == "buildx imagetools inspect --raw" ]]; then
  cat "$FAKE_INDEX_JSON"
elif [[ "$1 $2 $3" == "buildx imagetools inspect" ]]; then
  if [[ -n "${FAKE_INSPECT_ERROR:-}" ]]; then
    echo "ERROR: $4: $FAKE_INSPECT_ERROR" >&2
    exit 1
  fi
  if [[ "$4" == "${FAKE_OTHER_NAME:-}" ]]; then cat "$FAKE_OTHER_JSON"; else cat "$FAKE_IMAGE_JSON"; fi
fi
EOF
chmod +x "$work/bin/docker"
export PATH="$work/bin:$PATH"
export FAKE_DOCKER_LOG="$work/docker.log"
export FAKE_INDEX_JSON="$work/index.json"
export FAKE_IMAGE_JSON="$work/image.json"

# Three commits on main, and one on a branch that starts at the second.
git init -q --bare "$work/origin.git"
git init -q -b main "$work/repo"
cd "$work/repo"
commit() {
  git -c user.name=test -c user.email=test@example.com commit -q --allow-empty -m "$1"
  git rev-parse HEAD
}
first=$(commit first)
older=$(commit older)
newer=$(commit newer)
git remote add origin "$work/origin.git"
git push -q origin main
git checkout -q -b branch "$older"
beside=$(commit beside)

image_of() {
  # image_of REVISION is an image built from it, or one without the label.
  if [[ -z "$1" ]]; then echo '{"config":{}}'; return; fi
  echo '{"config":{"Labels":{"org.opencontainers.image.revision":"'"$1"'"}}}'
}

published() {
  # published REVISION [ARM64_REVISION] says what `latest` names now: one
  # image alone, or one for each of two platforms.
  if [[ $# -eq 1 ]]; then image_of "$1"; else
    echo "{\"linux/amd64\":$(image_of "$1"),\"linux/arm64\":$(image_of "$2")}"
  fi >"$FAKE_IMAGE_JSON"
}
published "$older"

amd64=sha256:1111111111111111111111111111111111111111111111111111111111111111
arm64=sha256:2222222222222222222222222222222222222222222222222222222222222222

write_index() {
  # write_index PLATFORM... writes an index with one manifest per platform
  # plus one attestation manifest each, unless ATTESTATIONS overrides the
  # attestation count.
  local entries=() p os arch
  for p in "$@"; do
    os=${p%%/*}; arch=${p##*/}
    entries+=("{\"platform\":{\"os\":\"$os\",\"architecture\":\"$arch\"}}")
  done
  local n=${ATTESTATIONS:-$#}
  for ((i = 0; i < n; i++)); do
    entries+=('{"platform":{"os":"unknown","architecture":"unknown"}}')
  done
  printf '{"manifests":[%s]}' "$(IFS=,; echo "${entries[*]}")" >"$FAKE_INDEX_JSON"
}

failures=0
check() {
  local name=$1; shift
  if "$@"; then echo "ok   $name"; else echo "FAIL $name"; failures=$((failures + 1)); fi
}

case_two_platforms_two_repos() {
  : >"$FAKE_DOCKER_LOG"
  write_index linux/amd64 linux/arm64
  "$script" --revision "$newer" --suffix -cpu --version 0.2.0 --platforms linux/amd64,linux/arm64 \
    --repo docker.io/pipestreamai/grparse --repo git.rokkon.com/ai-pipestream/grparse \
    "$amd64" "${arm64#sha256:}" >/dev/null
  grep -qxF "buildx imagetools create -t docker.io/pipestreamai/grparse:latest-cpu -t docker.io/pipestreamai/grparse:0.2.0-cpu docker.io/pipestreamai/grparse@$amd64 docker.io/pipestreamai/grparse@$arm64" "$FAKE_DOCKER_LOG" &&
  grep -qxF "buildx imagetools create -t git.rokkon.com/ai-pipestream/grparse:latest-cpu -t git.rokkon.com/ai-pipestream/grparse:0.2.0-cpu git.rokkon.com/ai-pipestream/grparse@$amd64 git.rokkon.com/ai-pipestream/grparse@$arm64" "$FAKE_DOCKER_LOG" &&
  [[ $(grep -c "imagetools inspect --raw" "$FAKE_DOCKER_LOG") -eq 4 ]]
}

case_no_version_only_latest() {
  : >"$FAKE_DOCKER_LOG"
  write_index linux/amd64
  "$script" --revision "$newer" --suffix '' --version '' --platforms linux/amd64 \
    --repo docker.io/pipestreamai/grparse "$amd64" >/dev/null
  grep -qxF "buildx imagetools create -t docker.io/pipestreamai/grparse:latest docker.io/pipestreamai/grparse@$amd64" "$FAKE_DOCKER_LOG" &&
  ! grep -q "0\.2\.0" "$FAKE_DOCKER_LOG"
}

case_missing_leg_refuses_before_docker() {
  : >"$FAKE_DOCKER_LOG"
  write_index linux/amd64 linux/arm64
  ! "$script" --revision "$newer" --suffix -cpu --version 0.2.0 --platforms linux/amd64,linux/arm64 \
    --repo docker.io/pipestreamai/grparse "$amd64" >/dev/null 2>&1 &&
  [[ ! -s "$FAKE_DOCKER_LOG" ]]
}

case_missing_platform_in_index_fails() {
  : >"$FAKE_DOCKER_LOG"
  write_index linux/amd64
  ! "$script" --revision "$newer" --suffix -cpu --version '' --platforms linux/amd64,linux/arm64 \
    --repo docker.io/pipestreamai/grparse "$amd64" "$arm64" >/dev/null 2>&1
}

case_missing_attestation_fails() {
  : >"$FAKE_DOCKER_LOG"
  ATTESTATIONS=0 write_index linux/amd64
  ! "$script" --revision "$newer" --suffix '' --version '' --platforms linux/amd64 \
    --repo docker.io/pipestreamai/grparse "$amd64" >/dev/null 2>&1
}

case_bad_digest_refused() {
  : >"$FAKE_DOCKER_LOG"
  ! "$script" --revision "$newer" --suffix '' --version '' --platforms linux/amd64 \
    --repo docker.io/pipestreamai/grparse "sha256:nope" 2>/dev/null &&
  [[ ! -s "$FAKE_DOCKER_LOG" ]]
}

publish_commit() {
  # publish_commit REVISION VERSION
  : >"$FAKE_DOCKER_LOG"
  write_index linux/amd64
  "$script" --revision "$1" --suffix -cpu --version "$2" --platforms linux/amd64 \
    --repo docker.io/pipestreamai/grparse "$amd64"
}

created() {
  # created TAG... holds when the run created exactly these tags.
  local tag args=
  for tag in "$@"; do args+="-t docker.io/pipestreamai/grparse:$tag "; done
  [[ $(grep "imagetools create" "$FAKE_DOCKER_LOG" || true) == \
    "${args:+buildx imagetools create ${args}docker.io/pipestreamai/grparse@$amd64}" ]]
}

case_older_commit_leaves_latest() {
  # One image, two of one commit, and two that differ, either way round.
  local now
  for now in "$newer" "$newer $newer" "$older $newer" "$newer $older"; do
    # shellcheck disable=SC2086
    published $now
    publish_commit "$older" '' >"$work/said" && created &&
    grep -qF "docker.io/pipestreamai/grparse:latest-cpu stays: its image is from $newer" "$work/said" || return 1
  done
}

case_older_commit_takes_latest_from_one_before() {
  # Main has moved on while the run built its image.
  local now
  for now in "$first" "$older" "$first $older"; do
    # shellcheck disable=SC2086
    published $now
    publish_commit "$older" '' >/dev/null && created latest-cpu || return 1
  done
}

case_old_run_of_main_leaves_latest() {
  # Checkout has set origin's main to the run's own commit. One is on main
  # still, and a forced push took the other off it. Neither may take the name,
  # also not when nobody can tell from which commit its image is.
  local own now
  for own in "$older" "$beside"; do
    for now in "$newer" 0000000000000000000000000000000000000000 ''; do
      published "$now"
      git update-ref refs/remotes/origin/main "$own"
      publish_commit "$own" '' >/dev/null && created || return 1
      published "$own" "$now"
      publish_commit "$own" '' >/dev/null && created || return 1
    done
  done
  published "$beside"
  publish_commit "$older" '' >/dev/null && created || return 1
  # Nor is an answer without a whole commit an older one, for one platform or
  # all.
  local nothing answer known
  known=$(image_of "$first")
  for nothing in '{}' null "${known/$first/}" "${known/$first/\\n}" "${known/$first/${first:0:12}}" \
                 "${known/$first/$first\\n$first}" "${known/$first/$first\\u0000}"; do
    for answer in "$nothing" "{\"linux/amd64\":$known,\"linux/arm64\":$nothing}" \
                  "{\"linux/amd64\":$nothing,\"linux/arm64\":$known}"; do
      echo "$answer" >"$FAKE_IMAGE_JSON"
      publish_commit "$older" '' >/dev/null && created || return 1
    done
  done
}

case_commit_beside_main_leaves_latest() {
  # A tag somebody set on a branch gives out its version and nothing else,
  # even when `latest` is from the commit the branch starts at.
  local now
  for now in "$older" "$newer" "$beside" ''; do
    published "$now"
    publish_commit "$beside" 0.2.0 >"$work/said" && created 0.2.0-cpu &&
    grep -qF "grparse:latest-cpu stays: $beside is not on main" "$work/said" || return 1
  done
}

case_older_commit_still_gets_its_version() {
  published "$newer"
  publish_commit "$older" 0.2.0 >/dev/null && created 0.2.0-cpu
}

case_main_names_latest() {
  # Main's head takes the name from an earlier commit, itself, a branch, a
  # commit this clone does not have, and an image that names none.
  local now
  for now in "$older" "$newer" "$beside" 0000000000000000000000000000000000000000 ''; do
    published "$now"
    publish_commit "$newer" '' >/dev/null && created latest-cpu || return 1
  done
  # A branch that is ahead of main too.
  published "$(git commit-tree -p "$newer" -m ahead "$newer^{tree}")"
  publish_commit "$newer" '' >/dev/null && created latest-cpu
}

case_first_publish_names_latest() {
  local own
  for own in "$older" "$newer"; do
    FAKE_INSPECT_ERROR='not found' publish_commit "$own" '' >/dev/null && created latest-cpu || return 1
  done
}

case_each_registry_is_asked() {
  # The first registry is behind and the second is ahead, then the reverse.
  local hub=docker.io/pipestreamai/grparse forge=git.rokkon.com/ai-pipestream/grparse behind ahead
  published "$older" && cp "$FAKE_IMAGE_JSON" "$work/behind.json"
  published "$newer"
  for behind in "$hub" "$forge"; do
    if [[ "$behind" == "$hub" ]]; then ahead=$forge; else ahead=$hub; fi
    : >"$FAKE_DOCKER_LOG"
    write_index linux/amd64
    FAKE_OTHER_NAME="$behind:latest" FAKE_OTHER_JSON="$work/behind.json" \
      "$script" --revision "$older" --suffix '' --version '' --platforms linux/amd64 \
      --repo "$hub" --repo "$forge" "$amd64" >/dev/null &&
    grep -qxF "buildx imagetools create -t $behind:latest $behind@$amd64" "$FAKE_DOCKER_LOG" &&
    ! grep -qF "create -t $ahead:" "$FAKE_DOCKER_LOG" || return 1
  done
}

case_unreadable_registry_fails() {
  ! FAKE_INSPECT_ERROR='429 Too Many Requests' publish_commit "$older" '' >/dev/null 2>&1 && created || return 1
  # An image the registry has only in part is no free name either.
  ! FAKE_INSPECT_ERROR="content at $arm64: not found" publish_commit "$older" '' >/dev/null 2>&1 && created || return 1
  echo 'no json' >"$FAKE_IMAGE_JSON"
  ! publish_commit "$older" '' >/dev/null 2>&1 && created
}

case_unknown_own_revision_fails() {
  ! FAKE_INSPECT_ERROR='not found' publish_commit ffffffffffffffffffffffffffffffffffffffff '' >/dev/null 2>&1 && created
}

case_annotated_tag_is_its_commit() {
  git -c user.name=test -c user.email=test@example.com tag -a -m release v0.2.0 "$newer"
  published "$beside"
  publish_commit v0.2.0 '' >/dev/null && created latest-cpu
}

case_shallow_clone_fails() {
  published "$newer"
  git clone -q --depth 1 "file://$work/repo" "$work/shallow" &&
  ! (cd "$work/shallow" && publish_commit HEAD '') >/dev/null 2>&1 && created
}

case_origin_that_does_not_answer_fails() {
  published "$older"
  git clone -q "$work/repo" "$work/alone" && git -C "$work/alone" remote set-url origin "$work/nowhere" &&
  ! (cd "$work/alone" && publish_commit "$newer" '') >/dev/null 2>&1 && created
}

case_damaged_clone_fails() {
  # Both commits are there, and the one between them is not.
  local middle last
  git clone -q "$work/repo" "$work/damaged" && git -C "$work/damaged" checkout -q "$newer" || return 1
  middle=$(cd "$work/damaged" && commit middle) && last=$(cd "$work/damaged" && commit last) || return 1
  rm -f "$work/damaged/.git/objects/${middle:0:2}/${middle:2}"
  published "$last"
  ! (cd "$work/damaged" && publish_commit "$older" '') >/dev/null 2>&1 && created
}

case_git_that_fails_fails_the_run() {
  # Whatever git is asked, a failure is no answer, also when it says something
  # before it fails.
  local real asked
  real=$(command -v git)
  mkdir -p "$work/broken"
  published "$first"
  for asked in 'rev-parse --quiet --verify' 'rev-parse --is-shallow-repository' fetch \
               'rev-parse refs/remotes/origin/main' merge-base cat-file; do
    printf '#!/bin/sh\ncase "$*" in "%s"*) echo false; exit 128 ;; esac\nexec "%s" "$@"\n' \
      "$asked" "$real" >"$work/broken/git"
    chmod +x "$work/broken/git"
    ! PATH="$work/broken:$PATH" publish_commit "$older" '' >/dev/null 2>&1 && created || return 1
  done
}

case_nothing_is_left_behind() {
  # The cases before this one succeeded and failed in every way there is.
  [[ -z "$(ls -A "$TMPDIR")" ]]
}

check "two platforms, two repos, version and latest tags" case_two_platforms_two_repos
check "no version publishes only latest" case_no_version_only_latest
check "a missing leg refuses before touching docker" case_missing_leg_refuses_before_docker
check "an index short of a platform fails the gate" case_missing_platform_in_index_fails
check "an index without attestations fails the gate" case_missing_attestation_fails
check "a malformed digest is refused" case_bad_digest_refused
check "an older commit leaves latest alone" case_older_commit_leaves_latest
check "an older commit still gets its version tag" case_older_commit_still_gets_its_version
check "an older commit takes latest from one before it" case_older_commit_takes_latest_from_one_before
check "main's head names latest" case_main_names_latest
check "an old run of main leaves latest alone" case_old_run_of_main_leaves_latest
check "a commit beside main leaves latest alone" case_commit_beside_main_leaves_latest
check "the first publish of a name works" case_first_publish_names_latest
check "each registry is asked for itself" case_each_registry_is_asked
check "a registry that does not answer, or not in JSON, fails the run" case_unreadable_registry_fails
check "a revision git does not know fails the run" case_unknown_own_revision_fails
check "an annotated tag stands for its commit" case_annotated_tag_is_its_commit
check "a clone without history fails the run" case_shallow_clone_fails
check "an origin that does not answer fails the run" case_origin_that_does_not_answer_fails
check "a clone that misses a commit fails the run" case_damaged_clone_fails
check "a git that fails fails the run" case_git_that_fails_fails_the_run
check "no temporary file is left behind" case_nothing_is_left_behind

[[ $failures -eq 0 ]] || { echo "$failures case(s) failed" >&2; exit 1; }
echo "test-publish-manifests: OK"
