#!/bin/sh
# Pins scripts/fuzz-smoke-run.sh, the hard cap around every fuzz-smoke target.
# Run from the repository root. Uses throwaway fake fuzzers, so it needs no
# clang and takes about ten seconds.
#
# Why it exists: run 1504 on main (2026-12-14) lost a 30 s fuzz step for
# 13 min 35 s and said nothing about why. These cases hold the three things
# that would have caught it: a cap that cannot be left out, a watchdog that
# kills and reports a fuzzer that outlives its caps, and a ci.yml in which
# no fuzz step runs without both.
set -eu

wrapper=scripts/fuzz-smoke-run.sh
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0

check() {
  # check NAME CONDITION-EXIT-CODE
  if [ "$2" -ne 0 ]; then
    echo "FAIL: $1" >&2
    fail=1
  fi
}

contains() { grep -q -F -- "$2" "$1"; }

fake() {
  # fake NAME BODY: an executable stand-in for a fuzz target
  printf '#!/bin/sh\n%s\n' "$2" >"$work/$1"
  chmod +x "$work/$1"
}

# 1. A cap left out or mistyped refuses to start: exit 2, and says which.
fake ok 'echo "Done 1 runs in 0 second(s)"'
rc=0; bash "$wrapper" "$work/ok" corpus -timeout=25 >"$work/o1" 2>&1 || rc=$?
check "no -max_total_time exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
check "no -max_total_time says so" $(contains "$work/o1" "no -max_total_time" && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" corpus -max_total_time=30 >"$work/o2" 2>&1 || rc=$?
check "no -timeout exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
check "no -timeout says so" $(contains "$work/o2" "no -timeout" && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" -max_total_time=0 -timeout=25 >"$work/o3" 2>&1 || rc=$?
check "-max_total_time=0 (unlimited) exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" -max_total_time=30s -timeout=25 >"$work/o4" 2>&1 || rc=$?
check "-max_total_time=30s exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" -max_total_time=30 -timeout=0 >"$work/o5" 2>&1 || rc=$?
check "-timeout=0 exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" -max_total_time=9999 -timeout=25 >"$work/o6" 2>&1 || rc=$?
check "-max_total_time=9999 exits 2" $([ "$rc" -eq 2 ] && echo 0 || echo 1)
rc=0; bash "$wrapper" "$work/ok" -max_total_time=30 -timeout=25 >"$work/o7" 2>&1 || rc=$?
check "a well-formed cap runs" $([ "$rc" -eq 0 ] && echo 0 || echo 1)

# 2. A fuzzer that outlives its caps is killed and reported, twice, then
# exit 124, in a few seconds (slack 1 s makes the hard cap 3 s here).
fake hang 'exec sleep 7654'
start=$(date +%s)
rc=0
FUZZ_SMOKE_SLACK_SECONDS=1 bash "$wrapper" "$work/hang" -max_total_time=1 -timeout=1 >"$work/h" 2>&1 || rc=$?
took=$(($(date +%s) - start))
check "a hang exits 124" $([ "$rc" -eq 124 ] && echo 0 || echo 1)
check "a hang is reported on attempt 1" $(contains "$work/h" "HUNG attempt 1 of 2" && echo 0 || echo 1)
check "a hang is reported on attempt 2" $(contains "$work/h" "HUNG attempt 2 of 2" && echo 0 || echo 1)
check "a hang dumps the process state" $(contains "$work/h" "--- the hung process" && echo 0 || echo 1)
check "a hang dumps the host state" $(contains "$work/h" "--- the host" && echo 0 || echo 1)
check "a hang ends in an error annotation" $(contains "$work/h" "::error::" && echo 0 || echo 1)
check "two hangs take under 30 s (took $took s)" $([ "$took" -lt 30 ] && echo 0 || echo 1)
check "the hung process is dead" $(pgrep -f 'sleep 7654' >/dev/null 2>&1 && echo 1 || echo 0)

# 3. One hang, then a pass: exit 0 with a warning that names the hang.
fake flaky 'if [ -e "'$work'/flaky.once" ]; then echo "Done 1 runs in 0 second(s)"; exit 0; fi
touch "'$work'/flaky.once"
exec sleep 7655'
rc=0
FUZZ_SMOKE_SLACK_SECONDS=1 bash "$wrapper" "$work/flaky" -max_total_time=1 -timeout=1 >"$work/f" 2>&1 || rc=$?
check "hang then pass exits 0" $([ "$rc" -eq 0 ] && echo 0 || echo 1)
check "hang then pass warns" $(contains "$work/f" "::warning::" && echo 0 || echo 1)
check "hang then pass kept the dump" $(contains "$work/f" "HUNG attempt 1 of 2" && echo 0 || echo 1)

# 4. A libFuzzer finding passes through untouched and is not retried.
fake finding 'echo x >>"'$work'/finding.calls"
echo "ERROR: libFuzzer: deadly signal"
exit 77'
rc=0
bash "$wrapper" "$work/finding" -max_total_time=30 -timeout=25 >"$work/x" 2>&1 || rc=$?
check "a finding keeps its exit code 77" $([ "$rc" -eq 77 ] && echo 0 || echo 1)
check "a finding is run once" $([ "$(wc -l <"$work/finding.calls")" -eq 1 ] && echo 0 || echo 1)
check "a finding keeps its message" $(contains "$work/x" "ERROR: libFuzzer: deadly signal" && echo 0 || echo 1)

# 5. libpng's per-input diagnostics do not fill the log; the rest stays.
fake noisy 'i=0
while [ "$i" -lt 5000 ]; do echo "libpng error: IDAT: CRC error"; i=$((i + 1)); done
echo "libpng warning: IDAT: incorrect data check"
echo "Done 10 runs in 1 second(s)"'
rc=0
bash "$wrapper" "$work/noisy" -max_total_time=30 -timeout=25 >"$work/n" 2>&1 || rc=$?
check "a noisy run passes" $([ "$rc" -eq 0 ] && echo 0 || echo 1)
check "libpng lines are dropped" $(contains "$work/n" "libpng error" && echo 1 || echo 0)
check "the drop is counted" $(contains "$work/n" "dropped 5001 libpng diagnostic lines" && echo 0 || echo 1)
check "the libFuzzer summary stays" $(contains "$work/n" "Done 10 runs" && echo 0 || echo 1)

# 6. ci.yml: every fuzz step goes through the wrapper, names both caps and
# has its own step timeout, so none can be added or edited back to a bare run.
python3 - <<'PY' || fail=1
import re, sys
text = open(".github/workflows/ci.yml").read()
job = re.search(r"\n  fuzz-smoke:\n(.*?)\n  [a-z][a-z-]*:\n", text, re.S)
if not job:
    sys.exit("FAIL: no fuzz-smoke job in ci.yml")
steps = re.split(r"\n      - ", job.group(1))
fuzz = [s for s in steps if s.startswith("name: Fuzz ")]
bad = []
if len(fuzz) < 6:
    bad.append("expected at least 6 fuzz steps, found %d" % len(fuzz))
for s in fuzz:
    name = s.splitlines()[0]
    if "scripts/fuzz-smoke-run.sh ./build-fuzz/" not in s:
        bad.append(name + ": does not run through scripts/fuzz-smoke-run.sh")
    if re.search(r"^\s+\./build-fuzz/", s, re.M):
        bad.append(name + ": runs a fuzzer bare")
    if "-max_total_time=" not in s or "-timeout=" not in s:
        bad.append(name + ": lacks -max_total_time= or -timeout=")
    m = re.search(r"timeout-minutes: (\d+)", s)
    if not m or not 1 <= int(m.group(1)) <= 5:
        bad.append(name + ": lacks a step timeout-minutes of 1 to 5")
for b in bad:
    print("FAIL: " + b, file=sys.stderr)
sys.exit(1 if bad else 0)
PY

[ "$fail" -eq 0 ] && echo "fuzz-smoke-run-test: ok"
exit "$fail"
