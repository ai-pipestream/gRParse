#!/bin/sh
# Pins scripts/run-sanitizer-shards.sh: every test the single ctest run had is
# run exactly once, only one shard's executables exist at a time, a failing
# test or a shard that selects the wrong tests fails the run, a shard that does
# not build stops it, and the Sanitizer battery calls the script instead of
# building every test executable at once. Also runs the battery's own steps from
# the workflow file, to pin that the compile cache outlives a run that fails or
# is stopped at the time limit. Run from the repository root. Fake ctest, ninja,
# cmake and docker stand in for the build, so it needs none.
set -eu

script=scripts/run-sanitizer-shards.sh
workflow=.github/workflows/sanitize.yml
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0

check() {
  # check NAME EXPECTED ACTUAL
  if [ "$2" != "$3" ]; then
    echo "FAIL: $1: expected '$2', got '$3'" >&2
    fail=1
  fi
}

bin="$work/bin"
build="$work/build"
mkdir -p "$bin"

# Seven executable tests, two script tests, one support target, and the
# stack/eval/bench tests the suite's label filter leaves out (never listed).
printf '%s\n' alpha-test bravo-test charlie-test delta-test echo-test foxtrot-test golf-test \
  >"$work/exes"
printf '%s\n' source-digest-script check-skips-script >"$work/scripts"

# ctest -N lists (optionally by -R); ctest without -N runs, logging the
# regex, how many executables exist at that moment, and failing when asked.
cat >"$bin/ctest" <<'FAKE'
#!/bin/sh
list=false regex=. dir=
echo "$*" >>"$FAKE_DIR/ctestcalls"
while [ $# -gt 0 ]; do
  case "$1" in
    -N) list=true ;;
    -R) regex="$2"; shift ;;
    --test-dir) dir="$2"; shift ;;
  esac
  shift
done
cat "$FAKE_DIR/exes" "$FAKE_DIR/scripts" | grep -E "$regex" >"$FAKE_DIR/selected" || true
if [ "$list" = true ]; then
  n=0
  while read -r name; do
    n=$((n + 1))
    printf '  Test  #%s: %s\n' "$n" "$name"
  done <"$FAKE_DIR/selected"
  count=$(wc -l <"$FAKE_DIR/selected")
  [ -z "${FAKE_MISMATCH:-}" ] || count=$((count + 1))
  printf '\nTotal Tests: %s\n' "$count"
  exit 0
fi
printf '%s\n' "$(tr '\n' ' ' <"$FAKE_DIR/selected")" >>"$FAKE_DIR/runs"
present=$(find "$dir" -maxdepth 1 -name '*-test' -type f | wc -l)
printf '%s\n' "$present" >>"$FAKE_DIR/present"
if [ -n "${FAKE_FAIL_TEST:-}" ] && grep -qx "$FAKE_FAIL_TEST" "$FAKE_DIR/selected"; then
  exit 8
fi
exit 0
FAKE

cat >"$bin/ninja" <<'FAKE'
#!/bin/sh
case "$*" in
  *"-t targets all"*)
    while read -r name; do echo "$name: CXX_EXECUTABLE_LINKER__$name"; done <"$FAKE_DIR/exes"
    echo "CMakeFiles/x.dir/x.cpp.o: CXX_COMPILER__x"
    ;;
  *"-t query grparse-tests"*)
    echo "grparse-tests:"
    echo "  input: phony"
    echo "    CMakeFiles/grparse-tests"
    cat "$FAKE_DIR/exes" | sed 's/^/    /'
    echo "    support-tool"
    echo "  outputs:"
    ;;
esac
FAKE

cat >"$bin/cmake" <<'FAKE'
#!/bin/sh
dir="$2"
shift 3 # --build DIR --parallel N: the flag values are skipped below
targets=
while [ $# -gt 0 ]; do
  case "$1" in
    --target) shift; while [ $# -gt 0 ]; do targets="$targets $1"; shift; done ;;
    *) shift ;;
  esac
done
printf '%s\n' "$targets" >>"$FAKE_DIR/builds"
if [ -n "${FAKE_BUILD_FAIL:-}" ]; then
  case " $targets " in *" $FAKE_BUILD_FAIL "*) exit 1 ;; esac
fi
for t in $targets; do : >"$dir/$t"; done
FAKE
chmod +x "$bin/ctest" "$bin/ninja" "$bin/cmake"

run() {
  # run [VAR=value ...]: sets rc and the logs
  rm -rf "$build"
  mkdir -p "$build"
  : >"$work/runs"
  : >"$work/ctestcalls"
  : >"$work/builds"
  : >"$work/present"
  rc=0
  env FAKE_DIR="$work" PATH="$bin:$PATH" GRPARSE_SHARD_SIZE=3 GRPARSE_BUILD_JOBS=2 "$@" \
    sh "$script" "$build" >"$work/log" 2>&1 || rc=$?
}

# A clean run: shards of 3, 3 and 1 after the script tests and the support
# target, each test run once, never more than a shard of executables at once.
run
check "clean run exits 0" 0 "$rc"
check "support target built first, then the shards" \
  "support-tool|alpha-test bravo-test charlie-test|delta-test echo-test foxtrot-test|golf-test" \
  "$(sed 's/^ *//' "$work/builds" | tr '\n' '|' | sed 's/|$//')"
ran=$(tr ' ' '\n' <"$work/runs" | grep . | sort | tr '\n' ' ')
want=$(printf '%s\n' alpha-test bravo-test charlie-test delta-test echo-test foxtrot-test golf-test \
  source-digest-script check-skips-script | sort | tr '\n' ' ')
check "every test run exactly once" "$want" "$ran"
check "at most one shard of executables at a time" 3 "$(sort -n "$work/present" | tail -1)"
left=$(find "$build" -maxdepth 1 -name '*-test' -type f | wc -l)
check "no test executable left behind" 0 "$left"
# Every ctest call (the listing, each shard's count check and its run) carries
# the label filter the single run had, so no shard can pick up a test the
# suite excludes.
check "every ctest call keeps the label filter" 0 \
  "$(grep -vc -e '-L grparse -LE stack|eval|bench' "$work/ctestcalls" || true)"
check "ctest was called" 1 "$([ -s "$work/ctestcalls" ] && echo 1 || echo 0)"
grep -q "9 of 9 tests run" "$work/log" || { echo "FAIL: summary line missing" >&2; fail=1; }

# A failing test fails the run, after the later shards still ran.
run FAKE_FAIL_TEST=bravo-test
check "failing test exits 1" 1 "$rc"
check "later shards still built" 4 "$(grep -c . "$work/builds")"
check "later shards still ran" 1 "$(tail -1 "$work/runs" | grep -c golf-test)"

# A shard that does not build stops the run before the next one.
run FAKE_BUILD_FAIL=delta-test
check "build failure exits nonzero" 1 "$([ "$rc" -ne 0 ] && echo 1 || echo 0)"
check "build failure stops later shards" 0 "$(grep -c golf-test "$work/builds")"

# A shard whose regex selects other than its own tests fails the run.
run FAKE_MISMATCH=1
check "wrong selection exits 1" 1 "$rc"
grep -q "expected" "$work/log" || { echo "FAIL: mismatch not reported" >&2; fail=1; }

# No tests listed is an error, not a pass.
printf '' >"$work/exes"
printf '' >"$work/scripts"
run
check "no tests exits 1" 1 "$rc"

# The Sanitizer battery runs the script, and no longer builds every test
# executable at once or runs one ctest over all of them.
if grep -q 'run-sanitizer-shards.sh /build' "$workflow"; then :; else
  echo "FAIL: $workflow does not call run-sanitizer-shards.sh" >&2
  fail=1
fi
if grep -qE 'cmake --build /build --target grparse-tests|ctest --test-dir /build .*-j 2' "$workflow"; then
  echo "FAIL: $workflow still builds every test executable at once" >&2
  fail=1
fi

# step NAME FILE: writes the shell of one workflow step to FILE; a step that is
# not there leaves an empty file.
step() {
  python3 - "$workflow" "$1" >"$2" <<'PY'
import sys
lines = open(sys.argv[1], encoding="utf-8").read().splitlines()
name = "      - name: " + sys.argv[2]
if name in lines:
    rest = lines[lines.index(name) + 1:]
    for line in rest[rest.index("        run: |") + 1:]:
        if line and not line.startswith(" " * 10):
            break
        print(line[10:])
PY
}

# A container is a directory here. Starting one writes a compiled object to its
# cache, then ends with FAKE_STATUS, or never when FAKE_HANG is set.
cat >"$bin/docker" <<'FAKE'
#!/bin/sh
command="$1"
shift
case "$command" in
  create) mkdir -p "$FAKE_DIR/container/ccache" "$FAKE_DIR/container/src"; echo container ;;
  cp)
    from="$1" to="$2"
    case "$from" in container:*) from="$FAKE_DIR/container${from#container:}" ;; esac
    case "$to" in container:*) to="$FAKE_DIR/container${to#container:}" ;; esac
    cp -R "$from" "$to" ;;
  start)
    echo object >"$FAKE_DIR/container/ccache/object"
    : >"$FAKE_DIR/started"
    [ -z "${FAKE_HANG:-}" ] || exec sleep 60
    exit "${FAKE_STATUS:-0}" ;;
  stop) [ -d "$FAKE_DIR/container" ] ;;
  rm) rm -rf "$FAKE_DIR/container" ;;
  *) echo "fake docker: $command" >&2; exit 1 ;;
esac
FAKE
chmod +x "$bin/docker"
step "Configure, build and run the suite under ASan/UBSan/LSan" "$work/build.sh"
step "Take the compile cache out of the container" "$work/take.sh"
mkdir -p "$work/checkout"

# battery STATUS_OR_HANG: the two steps as the runner runs them, the second one
# whatever became of the first. Sets rc and taken, their exit codes.
battery() {
  rm -rf "$work/runner" "$work/container" "$work/started"
  mkdir -p "$work/runner"
  rc=0
  if [ "$1" = hang ]; then
    (cd "$work/checkout" && exec env FAKE_DIR="$work" FAKE_HANG=1 PATH="$bin:$PATH" SEED_IMAGE=seed \
      RUNNER_TEMP="$work/runner" setsid bash -e "$work/build.sh") &
    pid=$!
    while [ ! -e "$work/started" ] && kill -0 "$pid" 2>/dev/null; do sleep 0.1; done
    kill -KILL "-$pid"
    wait "$pid" 2>/dev/null || rc=$?
  else
    (cd "$work/checkout" && env FAKE_DIR="$work" FAKE_STATUS="$1" PATH="$bin:$PATH" SEED_IMAGE=seed \
      RUNNER_TEMP="$work/runner" bash -e "$work/build.sh") || rc=$?
  fi
  taken=0
  env FAKE_DIR="$work" PATH="$bin:$PATH" RUNNER_TEMP="$work/runner" bash -e "$work/take.sh" \
    >"$work/log" 2>&1 || taken=$?
}

for how in 0 1 hang; do
  battery "$how"
  want=$how
  [ "$how" != hang ] || want=137
  check "battery ($how): the build step's exit code" "$want" "$rc"
  check "battery ($how): the cache is taken" 0 "$taken"
  check "battery ($how): the cache holds what was compiled" object \
    "$(cat "$work/runner/ccache/object" 2>/dev/null || true)"
  check "battery ($how): the container is removed" 0 "$([ -d "$work/container" ] && echo 1 || echo 0)"
done

# A job that failed before it had a container has no cache to take.
rm -rf "$work/runner"
mkdir -p "$work/runner"
taken=0
env FAKE_DIR="$work" PATH="$bin:$PATH" RUNNER_TEMP="$work/runner" bash -e "$work/take.sh" \
  >"$work/log" 2>&1 || taken=$?
check "no container: the step passes" 0 "$taken"

exit "$fail"
