#!/bin/sh
# Pins scripts/pull-buildkit.sh, and that every Buildx setup in publish.yml
# uses the image it pulled. Run from the repository root. A fake docker
# stands in for both registries, so it needs no daemon and no network.
set -eu

script=scripts/pull-buildkit.sh
workflow=.github/workflows/publish.yml
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0
mirror=mirror.gcr.io/moby/buildkit:buildx-stable-1
hub=moby/buildkit:buildx-stable-1

check() {
  # check NAME EXPECTED ACTUAL
  if [ "$2" != "$3" ]; then
    echo "FAIL: $1: expected '$2', got '$3'" >&2
    fail=1
  fi
}

# The fake logs each pull and succeeds when $work/answer says so: it is run
# with the image and the number of pulls so far.
cat >"$work/docker" <<'FAKE'
#!/bin/sh
echo "$2" >>"$FAKE_DIR/pulls"
echo "progress noise for $2"
sh "$FAKE_DIR/answer" "$2" "$(wc -l <"$FAKE_DIR/pulls")"
FAKE
chmod +x "$work/docker"

run() {
  # run ANSWER: sets rc, out (stdout) and pulls
  printf '%s\n' "$1" >"$work/answer"
  : >"$work/pulls"
  rc=0
  out=$(FAKE_DIR="$work" PATH="$work:$PATH" BUILDKIT_PULL_DELAYS="0 0" \
    sh "$script" 2>"$work/log") || rc=$?
  pulls=$(tr '\n' ' ' <"$work/pulls")
}

run 'exit 0'
check "mirror up: exit" 0 "$rc"
check "mirror up: output" "image=$mirror" "$out"
check "mirror up: pulls" "$mirror " "$pulls"

run "[ \"\$1\" = $hub ]"
check "mirror down: exit" 0 "$rc"
check "mirror down: output" "image=$hub" "$out"

run '[ "$2" -ge 5 ]'
check "third round: exit" 0 "$rc"
check "third round: output" "image=$mirror" "$out"
check "third round: pulls" "$mirror $hub $mirror $hub $mirror " "$pulls"

run 'exit 1'
check "both down: exit" 1 "$rc"
check "both down: output" "" "$out"
check "both down: pulls" "$mirror $hub $mirror $hub $mirror $hub " "$pulls"

setups=$(grep -c 'uses: docker/setup-buildx-action@' "$workflow")
pulled=$(grep -c 'sh scripts/pull-buildkit.sh >> "\$GITHUB_OUTPUT"' "$workflow")
used=$(grep -c 'driver-opts: image=\${{ steps.buildkit.outputs.image }}' "$workflow")
check "publish.yml: a pull before every Buildx setup" "$setups" "$pulled"
check "publish.yml: every Buildx setup uses the pulled image" "$setups" "$used"

[ "$fail" -eq 0 ] && echo "pull-buildkit: all checks passed"
exit "$fail"
