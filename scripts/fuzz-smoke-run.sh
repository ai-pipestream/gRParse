#!/usr/bin/env bash
# Runs one libFuzzer smoke target under a hard wall-clock cap.
#
#   scripts/fuzz-smoke-run.sh FUZZER [libFuzzer args and corpus dirs...]
#
# Run 1504 on main (2026-12-14): the JSON-LD fuzz step, capped at
# -max_total_time=30 -timeout=25, ran 13 min 35 s until the job's own timeout
# killed it, and the log had nothing to say why: the raster step's libpng
# diagnostics had already filled the 4.9 MB the log keeps, so no later step
# printed a line. The same source passed in four other runs, and 48 local
# runs of the same build, flags and seed corpus all ended in 32 s. So the
# fuzzer's own limits did not fire, and nothing outside it noticed.
#
# This wrapper adds the outside watch:
#   - it refuses to start (exit 2) unless -max_total_time=N and -timeout=N
#     are both present, whole seconds, and inside sane bounds, so a dropped or
#     mistyped cap cannot make a run unlimited;
#   - it kills the fuzzer when it outlives -max_total_time + -timeout + slack
#     (the slack is FUZZ_SMOKE_SLACK_SECONDS, 20 by default), after printing
#     what the process and the host were doing, and tries once more
#     (FUZZ_SMOKE_ATTEMPTS, 2 by default). A pass on the second attempt is a
#     warning, not silence; two hangs in a row fail with exit 124;
#   - it never retries a libFuzzer finding (a crash, a leak, an input that
#     passed -timeout): that exit code is passed through as it is;
#   - it drops libpng's per-input diagnostics from the log, which the raster
#     door writes thousands of lines a second, and keeps the last 300 lines.
set -u

die() {
  echo "fuzz-smoke-run: $*" >&2
  exit 2
}

[ $# -ge 1 ] || die "usage: fuzz-smoke-run.sh FUZZER [libFuzzer args...]"

max_total=""
per_input=""
for arg in "$@"; do
  case "$arg" in
    -max_total_time=*) max_total=${arg#*=} ;;
    -timeout=*) per_input=${arg#*=} ;;
  esac
done
[ -n "$max_total" ] || die "no -max_total_time=N: the run would have no time limit"
[ -n "$per_input" ] || die "no -timeout=N: a hung input would never be reported"
case "$max_total" in '' | *[!0-9]*) die "-max_total_time=$max_total is not a whole number of seconds" ;; esac
case "$per_input" in '' | *[!0-9]*) die "-timeout=$per_input is not a whole number of seconds" ;; esac
{ [ "$max_total" -ge 1 ] && [ "$max_total" -le 300 ]; } ||
  die "-max_total_time=$max_total is outside 1..300 seconds (0 means unlimited to libFuzzer)"
{ [ "$per_input" -ge 1 ] && [ "$per_input" -le 60 ]; } ||
  die "-timeout=$per_input is outside 1..60 seconds"

slack=${FUZZ_SMOKE_SLACK_SECONDS:-20}
attempts=${FUZZ_SMOKE_ATTEMPTS:-2}
case "$slack" in '' | *[!0-9]*) die "FUZZ_SMOKE_SLACK_SECONDS=$slack is not a whole number" ;; esac
case "$attempts" in '' | *[!0-9]*) die "FUZZ_SMOKE_ATTEMPTS=$attempts is not a whole number" ;; esac
[ "$attempts" -ge 1 ] || die "FUZZ_SMOKE_ATTEMPTS must be at least 1"
hard=$((max_total + per_input + slack))

show_log() {
  local dropped
  dropped=$(grep -c -E '^libpng (error|warning):' "$1")
  grep -v -E '^libpng (error|warning):' "$1" | tail -n 300
  if [ "${dropped:-0}" -gt 0 ]; then
    echo "fuzz-smoke-run: dropped ${dropped} libpng diagnostic lines"
  fi
}

dump_state() {
  local pid=$1 t
  echo "--- the hung process $pid"
  grep -E '^(Name|State|Threads|VmRSS|VmSwap):' "/proc/$pid/status" 2>/dev/null
  for t in /proc/"$pid"/task/*; do
    [ -r "$t/stat" ] || continue
    echo "thread ${t##*/} state=$(awk '{print $3}' "$t/stat" 2>/dev/null) wchan=$(cat "$t/wchan" 2>/dev/null)"
  done | head -n 20
  echo "--- the host"
  cat /proc/loadavg 2>/dev/null
  for t in cpu memory io; do
    [ -r "/proc/pressure/$t" ] && echo "pressure/$t: $(tr '\n' ' ' <"/proc/pressure/$t")"
  done
  command -v free >/dev/null 2>&1 && free -m | head -n 3
  ps -eo pid,stat,pcpu,pmem,etimes,comm --sort=-pcpu 2>/dev/null | head -n 8
}

attempt=1
while [ "$attempt" -le "$attempts" ]; do
  log=$(mktemp)
  start=$(date +%s)
  setsid "$@" >"$log" 2>&1 &
  pid=$!
  hung=0
  while kill -0 "$pid" 2>/dev/null; do
    if [ $(($(date +%s) - start)) -ge "$hard" ]; then
      hung=1
      break
    fi
    sleep 1
  done
  if [ "$hung" -eq 1 ]; then
    echo "fuzz-smoke-run: HUNG attempt $attempt of $attempts: $1 still running after ${hard}s" \
      "(-max_total_time=$max_total, -timeout=$per_input, ${slack}s slack)"
    dump_state "$pid"
    kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    show_log "$log"
    rm -f "$log"
    attempt=$((attempt + 1))
    continue
  fi
  wait "$pid"
  rc=$?
  show_log "$log"
  rm -f "$log"
  if [ "$rc" -eq 0 ]; then
    if [ "$attempt" -gt 1 ]; then
      echo "::warning::fuzz-smoke-run: $1 hung on $((attempt - 1)) earlier attempt(s) and passed on attempt $attempt; the state dump above says what the host was doing"
    fi
    exit 0
  fi
  echo "fuzz-smoke-run: $1 exited $rc after $(($(date +%s) - start))s on attempt $attempt: a libFuzzer finding or a fault, not retried"
  exit "$rc"
done
echo "::error::fuzz-smoke-run: $1 hung on all $attempts attempts (each killed after ${hard}s)"
exit 124
