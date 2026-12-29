#!/bin/sh
# Pins scripts/setup-buildkit.sh, and that the publish workflows set up Buildx with it
# and leaves it the time to retry. Run from the repository root. A fake docker
# stands in for both registries, so it needs no daemon and no network.
set -eu

script=scripts/setup-buildkit.sh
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

# The fake logs each call. A pull succeeds when $work/answer says so: it is
# run with the image and the number of pulls so far.
cat >"$work/docker" <<'FAKE'
#!/bin/sh
if [ "$1" != pull ]; then
  echo "$*" >>"$FAKE_DIR/buildx"
  exit 0
fi
echo "$2" >>"$FAKE_DIR/pulls"
sh "$FAKE_DIR/answer" "$2" "$(wc -l <"$FAKE_DIR/pulls")"
FAKE
chmod +x "$work/docker"

run() {
  # run ANSWER: sets rc, pulls and builder (the buildx calls)
  printf '%s\n' "$1" >"$work/answer"
  : >"$work/pulls"
  : >"$work/buildx"
  rc=0
  FAKE_DIR="$work" PATH="$work:$PATH" BUILDKIT_PULL_DELAYS="0 0" \
    sh "$script" >"$work/log" 2>&1 || rc=$?
  pulls=$(tr '\n' ' ' <"$work/pulls")
  builder=$(tr '\n' ';' <"$work/buildx")
}

created() {
  # created IMAGE: the buildx calls that make and boot a builder from it
  printf '%s' "buildx create --use --driver docker-container --driver-opt image=$1;buildx inspect --bootstrap;"
}

run 'exit 0'
check "mirror up: exit" 0 "$rc"
check "mirror up: pulls" "$mirror " "$pulls"
check "mirror up: builder" "$(created "$mirror")" "$builder"

run "[ \"\$1\" = $hub ]"
check "mirror down: exit" 0 "$rc"
check "mirror down: builder" "$(created "$hub")" "$builder"

run '[ "$2" -ge 5 ]'
check "third round: exit" 0 "$rc"
check "third round: pulls" "$mirror $hub $mirror $hub $mirror " "$pulls"

run 'exit 1'
check "both down: exit" 1 "$rc"
check "both down: builder" "" "$builder"
check "both down: pulls" "$mirror $hub $mirror $hub $mirror $hub " "$pulls"

# Every job that builds or assembles images sets Buildx up with the script,
# and declares timeout-minutes covering every pull hanging to its cap plus
# all the waits, with 25 minutes left for the job's own work.
delays=$(sed -n 's/^delays=.*-"\(.*\)"}$/\1/p' "$script")
cap=$(sed -n 's/^cap=.*-\([0-9]*\)}$/\1/p' "$script")
worst=$((2 * cap))
for delay in $delays; do worst=$((worst + delay + 2 * cap)); done

check_workflow() {
  # check_workflow WORKFLOW EXPECTED_JOBS
  wf=$1
  expected_jobs=$2
  name=$(basename "$wf")

  check "$name: no setup-buildx-action" 0 \
    "$(grep -c 'uses: docker/setup-buildx-action@' "$wf" || true)"

  jobs_with_script=$(awk '
    /^  [a-z-]+:$/ { job = substr($1, 1, length($1) - 1) }
    /run: sh scripts\/setup-buildkit.sh$/ { printf "%s ", job }' "$wf")
  check "$name: jobs using the script" "$expected_jobs" "$jobs_with_script"

  # Every declared non-5 timeout-minutes covers every pull hanging to its cap
  # plus all waits, with 25 minutes left for the job's own work (undeclared jobs
  # inherit GitHub Actions' 360 min default).
  limits=$(sed -n 's/^    timeout-minutes: \([0-9]*\)$/\1/p' "$wf")
  for minutes in $limits; do
    [ "$minutes" -eq 5 ] && continue # report-failure runs no Buildx
    check "$name: $minutes min covers a ${worst}s setup" yes \
      "$([ $((minutes * 60)) -ge $((worst + 1500)) ] && echo yes || echo no)"
  done

  # A step that has a limit of its own keeps the time for the whole setup in it.
  steps=$(awk '
    function flush() { if (uses && limit != "") printf "%s ", limit; uses = 0; limit = "" }
    /^      - / { flush() }
    /^        timeout-minutes: [0-9]+$/ { limit = $2 }
    /run: sh scripts\/setup-buildkit.sh$/ { uses = 1 }
    END { flush() }' "$wf")
  for minutes in $steps; do
    check "$name: a step limit of $minutes min covers a ${worst}s setup" yes \
      "$([ $((minutes * 60)) -ge "$worst" ] && echo yes || echo no)"
  done
}

check_workflow .github/workflows/publish.yml \
  "build publish build-demo-shell publish-demo-shell "
check_workflow .github/workflows/publish-deps.yml "seed "
check_workflow .github/workflows/publish-models.yml "publish-models "

[ "$fail" -eq 0 ] && echo "setup-buildkit: all checks passed"
exit "$fail"
