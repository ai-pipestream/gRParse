#!/bin/sh
# Builds and runs the grparse ctest suite a shard of tests at a time, and
# deletes each shard's test executables once its tests have run.
#
#   sh scripts/run-sanitizer-shards.sh <build dir>
#
# Under ASan/UBSan every test executable links the whole first-party and
# fetched static tree with instrumentation and -g, so each is ~450 MB: the 228
# executables (of 236 tests; the rest are scripts) were 102 GB, and the whole
# /build tree 113 GB, against the 108 GB a
# GitHub-hosted runner has left after free-runner-disk.sh. The Sanitizer
# battery's link step died with "No space left on device" at 985/1011. The
# executables are the only thing that grows with the suite, and no test needs
# another test's executable, so only one shard of them has to exist at a time.
#
# The tests run are the ones the single `ctest -L grparse -LE "stack|eval|bench"`
# run was (one name per test, none dropped, none added): the list comes from
# ctest -N, a shard whose regex does not match exactly its own tests fails the
# run, and a test that fails in one shard fails the run after the remaining
# shards have still built and run. A shard that does not build stops the run.
#
# Environment:
#   GRPARSE_SHARD_SIZE   test executables per shard (default 40, ~18 GB)
#   GRPARSE_CTEST_JOBS   ctest -j (default 2, as the single run used)
#   GRPARSE_BUILD_JOBS   build parallelism (default: nproc)
set -eu

build="${1:?build dir}"
size="${GRPARSE_SHARD_SIZE:-40}"
ctest_jobs="${GRPARSE_CTEST_JOBS:-2}"
build_jobs="${GRPARSE_BUILD_JOBS:-$(nproc)}"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

ctest --test-dir "$build" -N -L grparse -LE 'stack|eval|bench' |
  sed -n 's/^ *Test *#[0-9][0-9]*: *//p' > "$tmp/names"
total=$(wc -l < "$tmp/names")
if [ "$total" -eq 0 ]; then
  echo "::error::run-sanitizer-shards: ctest lists no grparse tests in $build" >&2
  exit 1
fi

# A test is a built executable when ninja has a target of its name; the rest
# are script tests with nothing to build or delete.
ninja -C "$build" -t targets all | sed 's/: .*//' > "$tmp/targets"
grep -Fxf "$tmp/targets" "$tmp/names" > "$tmp/exes" || true
grep -Fxvf "$tmp/targets" "$tmp/names" > "$tmp/scripts" || true

# What the umbrella target builds besides the tests themselves (the bench
# binary): built once, so a shard run has everything the single build had.
ninja -C "$build" -t query grparse-tests | sed -n 's/^    //p' |
  grep -Fxvf "$tmp/names" | grep -v '^CMakeFiles/' > "$tmp/support" || true

failed=0
ran=0

# run_tests <file with test names>: one ctest over exactly those tests.
run_tests() {
  count=$(wc -l < "$1")
  [ "$count" -gt 0 ] || return 0
  regex="^($(paste -sd'|' "$1"))\$"
  matched=$(ctest --test-dir "$build" -N -R "$regex" -L grparse -LE 'stack|eval|bench' |
    sed -n 's/^Total Tests: *//p')
  if [ "$matched" != "$count" ]; then
    echo "::error::run-sanitizer-shards: expected $count tests, ctest selects ${matched:-none}" >&2
    exit 1
  fi
  ran=$((ran + count))
  if ! ctest --test-dir "$build" --output-on-failure -R "$regex" \
      -L grparse -LE 'stack|eval|bench' -j "$ctest_jobs"; then
    failed=1
  fi
}

if [ -s "$tmp/support" ]; then
  # shellcheck disable=SC2046
  cmake --build "$build" --parallel "$build_jobs" --target $(cat "$tmp/support")
fi

run_tests "$tmp/scripts"

split -l "$size" -d "$tmp/exes" "$tmp/shard."
for shard in "$tmp"/shard.*; do
  [ -e "$shard" ] || break
  echo "== shard $(basename "$shard"): $(wc -l < "$shard") tests; /build holds $(du -sk "$build" | cut -f1) KB"
  # shellcheck disable=SC2046
  cmake --build "$build" --parallel "$build_jobs" --target $(cat "$shard")
  run_tests "$shard"
  while read -r name; do rm -f "$build/$name"; done < "$shard"
done

echo "run-sanitizer-shards: $ran of $total tests run"
if [ "$ran" -ne "$total" ]; then
  echo "::error::run-sanitizer-shards: ran $ran of $total tests" >&2
  exit 1
fi
exit "$failed"
