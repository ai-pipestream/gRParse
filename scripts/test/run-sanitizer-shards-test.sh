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
# A failing test's own output is what names the sanitizer report or the check.
# Listing calls (-N) do not run a test, so only the runs have to print it.
check "every ctest run prints failing test output" 0 \
  "$(grep -v -- ' -N' "$work/ctestcalls" | grep -vc -- '--output-on-failure' || true)"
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

# step NAME FILE: writes the shell of one workflow step to FILE, and its
# condition to FILE.if; a step that is not there leaves both empty.
step() {
  python3 - "$workflow" "$1" "$2" <<'PY'
import sys
lines = open(sys.argv[1], encoding="utf-8").read().splitlines()
name = "      - name: " + sys.argv[2]
body, condition, in_run = [], "", False
for line in lines[lines.index(name) + 1:] if name in lines else []:
    if line.startswith("      - "):
        break
    if in_run and line and not line.startswith(" " * 10):
        in_run = False
    if in_run:
        body.append(line[10:])
    elif line.startswith("        if: "):
        condition = line[len("        if: "):]
    in_run = in_run or line == "        run: |"
with open(sys.argv[3], "w", encoding="utf-8") as out:
    out.write("".join(line + "\n" for line in body))
with open(sys.argv[3] + ".if", "w", encoding="utf-8") as out:
    out.write(condition)
PY
}

# A container is a directory here. Starting one compiles an object into its
# cache (named as ccache names a result) unless FAKE_EMPTY is set, then ends
# with FAKE_STATUS, or never when FAKE_HANG is set. FAKE_COPY_FAILS names the
# copy that fails half way: in-source, in-cache or out.
cat >"$bin/docker" <<'FAKE'
#!/bin/sh
box="$FAKE_DIR/container"
command="$1"
shift
half_way() {
  [ "${FAKE_COPY_FAILS:-}" = "$1" ] || return 0
  mkdir -p "$2"
  : >"$2/partR"
  exit 1
}
case "$command" in
  create) mkdir -p "$box/src"; echo container ;;
  cp)
    case "$2" in
      container:/src) half_way in-source "$box/src"; cp -R "$1" "$box/src" ;;
      container:/ccache) half_way in-cache "$box/ccache"; cp -R "$1" "$box/ccache" ;;
      *)
        [ "$1" = container:/ccache ] || { echo "fake docker cp: $*" >&2; exit 1; }
        [ -e "$box/stopped" ] || { echo "fake docker: copied from a running container" >&2; exit 1; }
        half_way out "$2"
        cp -R "$box/ccache" "$2" ;;
    esac ;;
  start)
    [ "$*" = "-a container" ] || { echo "fake docker start: $*" >&2; exit 1; }
    [ -n "${FAKE_EMPTY:-}" ] || echo object >"$box/ccache/objectR"
    echo "$$" >"$FAKE_DIR/started"
    [ -z "${FAKE_HANG:-}" ] || exec sleep 60
    exit "${FAKE_STATUS:-0}" ;;
  stop) [ "$*" = "-t 5 container" ] && : >"$box/stopped" ;;
  rm) [ "$*" = "-f container" ] && rm -r "$box" ;;
  *) echo "fake docker: $command" >&2; exit 1 ;;
esac
FAKE
chmod +x "$bin/docker"
step "Configure, build and run the suite under ASan/UBSan/LSan" "$work/build.sh"
step "Take the compile cache out of the container" "$work/take.sh"
step "Save the sanitizer compile cache" "$work/save.sh"
mkdir -p "$work/checkout"

# battery [VAR=value ...]: the two steps as the runner runs them, the second one
# whatever became of the first, from a runner that restored one cached object.
# With FAKE_HANG the build is killed once its container runs. Sets rc and
# taken, their exit codes, and kept, the output the save step looks at.
battery() {
  rm -rf "$work/runner" "$work/container" "$work/started"
  mkdir -p "$work/runner/ccache"
  echo restored >"$work/runner/ccache/restoredR"
  : >"$work/output"
  set -- FAKE_DIR="$work" PATH="$bin:$PATH" SEED_IMAGE=seed RUNNER_TEMP="$work/runner" \
    GITHUB_OUTPUT="$work/output" "$@"
  rc=0
  (cd "$work/checkout" && exec env "$@" bash -e "$work/build.sh") >"$work/log" 2>&1 &
  build_pid=$!
  case "$*" in
    *FAKE_HANG=*)
      tries=0
      while [ ! -s "$work/started" ] && [ "$tries" -lt 100 ]; do
        sleep 0.1
        tries=$((tries + 1))
      done
      kill -KILL "$build_pid" 2>/dev/null || true
      [ ! -s "$work/started" ] || kill -KILL "$(cat "$work/started")" 2>/dev/null || true ;;
  esac
  wait "$build_pid" 2>/dev/null || rc=$?
  taken=0
  env "$@" bash -e "$work/take.sh" >>"$work/log" 2>&1 || taken=$?
  kept=$(cat "$work/output")
}

# after NAME RC TAKEN KEPT OBJECTS: what one battery run has to leave behind.
after() {
  check "$1: the build step's exit code" "$2" "$rc"
  check "$1: the cache step's exit code" "$3" "$taken"
  check "$1: what the save step is told" "$4" "$kept"
  [ -z "$4" ] || check "$1: the objects in the cache" "$5" \
    "$(find "$work/runner/ccache" -name '*R' | sed 's|.*/||' | sort | tr '\n' ' ')"
  check "$1: the container is removed" 0 "$([ -d "$work/container" ] && echo 1 || echo 0)"
}

# A run that passes, fails or is stopped keeps the cache it restored and what
# it compiled.
battery
after "passing run" 0 0 kept=true "objectR restoredR "
battery FAKE_STATUS=1
after "failing run" 1 0 kept=true "objectR restoredR "
battery FAKE_HANG=1
after "stopped run" 137 0 kept=true "objectR restoredR "

# A cache that is not whole is never saved: the build did not start, the cache
# was only half way into the container, or half way out of it.
battery FAKE_COPY_FAILS=in-source
after "no source" 1 0 ""
battery FAKE_COPY_FAILS=in-cache
after "half a cache in" 1 0 ""
battery FAKE_COPY_FAILS=out
after "half a cache out" 0 1 ""

# Nor is one without a compiled object.
rm -rf "$work/runner" "$work/container"
mkdir -p "$work/runner"
: >"$work/output"
for script_run in build take; do
  (cd "$work/checkout" && env FAKE_DIR="$work" FAKE_EMPTY=1 PATH="$bin:$PATH" SEED_IMAGE=seed \
    RUNNER_TEMP="$work/runner" GITHUB_OUTPUT="$work/output" bash -e "$work/$script_run.sh") >"$work/log" 2>&1 ||
    { echo "FAIL: nothing compiled: $script_run failed" >&2; fail=1; }
done
check "nothing compiled: what the save step is told" "" "$(cat "$work/output")"

# A job that failed before it had a container has no cache to take.
rm -rf "$work/runner"
mkdir -p "$work/runner"
taken=0
env FAKE_DIR="$work" PATH="$bin:$PATH" RUNNER_TEMP="$work/runner" GITHUB_OUTPUT="$work/output" \
  bash -e "$work/take.sh" >"$work/log" 2>&1 || taken=$?
check "no container: the cache step's exit code" 0 "$taken"
check "no container: what the save step is told" "" "$(cat "$work/output")"

# When the runner runs them: the cache step always, the save step only for a
# cache worth restoring, and on main, the one place whose cache every run can
# restore.
check "the cache step's condition" '${{ always() }}' "$(cat "$work/take.sh.if")"
check "the save step's condition" \
  "\${{ always() && steps.compile-cache.outputs.kept == 'true' && github.ref == 'refs/heads/main' }}" \
  "$(cat "$work/save.sh.if")"
# The id that condition names is the cache step's own, and that step comes
# first; with either wrong the condition is never true and no cache is saved.
check "the step whose id the save step names, and the next step" \
  "Take the compile cache out of the container|Save the sanitizer compile cache" \
  "$(awk '/^      -( |$)/ { step = index($0, "      - name: ") == 1 ? substr($0, 15) : "(a step with no name)"
                        if (found) { print kept "|" step; exit }
                        name = step }
          found && /^  [^ #]/ { print kept "|(another job)"; exit }
          $0 == "        id: compile-cache" { found = 1; kept = name }' "$workflow")"

exit "$fail"
