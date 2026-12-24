
#!/bin/sh
# Pins the fuzz-smoke apt cache key in .github/workflows/ci.yml against
# RUNNER_OS casing. Run from the repository root; Python stdlib only (the
# eval-tests runner has no PyYAML), so the two blocks are read as text.
#
# Why it exists: PR #114 fuzz-smoke job 45813 (run 17769, runner v12.13.2)
# asked for fuzz-smoke-apt-v1-Linux-ubuntu20- and got "Cache not found",
# while main job 45759 (runner v12.12.0) restored the saved
# fuzz-smoke-apt-v1-linux-ubuntu20-. The cold install of ~470 packages then
# ran past the 5-minute step timeout. This test extracts the key-building
# step and the restore-keys from ci.yml, runs the step with RUNNER_OS=Linux
# and RUNNER_OS=linux, and checks that both give the saved lowercase key and
# that restore-keys lists a lowercase prefix.
#
# Usage: sh scripts/test/fuzz-smoke-apt-key-test.sh [path/to/ci.yml]
set -eu
exec python3 - "${1:-.github/workflows/ci.yml}" <<'PY'
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ci_path = Path(sys.argv[1])
lines = ci_path.read_text().splitlines()


def indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def block_after(start: int, base: int) -> list[str]:
    # Lines following start that are indented deeper than base.
    out: list[str] = []
    for ln in lines[start + 1:]:
        if ln.strip() and indent(ln) <= base:
            break
        out.append(ln)
    return out


def dedent(block: list[str]) -> str:
    body = [ln for ln in block if ln.strip()]
    if not body:
        return ""
    cut = min(indent(ln) for ln in body)
    return "\n".join(ln[cut:] if ln.strip() else "" for ln in block).strip("\n") + "\n"


# The fuzz-smoke job.
job_start = next((i for i, ln in enumerate(lines) if re.match(r"^  fuzz-smoke:\s*$", ln)), None)
if job_start is None:
    print(f"FAIL: no fuzz-smoke job in {ci_path}")
    sys.exit(1)
job_lines_idx: list[int] = []
for i in range(job_start + 1, len(lines)):
    if lines[i].strip() and indent(lines[i]) <= 2:
        break
    job_lines_idx.append(i)

key_script: str | None = None
primary_expr: str | None = None
restore_keys: list[str] | None = None
for i in job_lines_idx:
    if lines[i].strip() == "id: apt-key":
        for k in range(i + 1, len(lines)):
            s = lines[k].strip()
            if s.startswith("- ") or (s and indent(lines[k]) <= 6):
                break
            if s.startswith("run:"):
                rest = s[len("run:"):].strip()
                key_script = dedent(block_after(k, indent(lines[k]))) if rest in ("|", "|-", ">", "") else rest + "\n"
                break
    if lines[i].strip().startswith("path:") and "fuzz-smoke-apt-archives" in lines[i]:
        restore_keys = []
        step_indent = indent(lines[i])
        for k in range(i + 1, len(lines)):
            s = lines[k].strip()
            if s.startswith("- ") and indent(lines[k]) < step_indent:
                break
            if s.startswith("key:"):
                primary_expr = s[len("key:"):].strip()
            if s.startswith("restore-keys:"):
                rest = s[len("restore-keys:"):].strip()
                if rest and rest not in ("|", "|-"):
                    restore_keys = [rest]
                else:
                    restore_keys = [ln.strip() for ln in block_after(k, indent(lines[k])) if ln.strip()]
                break

if key_script is None or primary_expr is None or restore_keys is None:
    print(f"FAIL: could not extract apt-key run ({key_script is not None}), cache key "
          f"({primary_expr is not None}) or restore-keys ({restore_keys is not None}) from {ci_path}")
    sys.exit(1)

# The key main saves with ImageOS=ubuntu20 and ImageVersion unset, as on the
# runner of job 45759. The version is the package list's (ci.yml).
saved_key = "fuzz-smoke-apt-v2-linux-ubuntu20-"
saved_prefix = "fuzz-smoke-apt-v2-linux-"

failures: list[str] = []


def build_key(runner_os: str) -> str:
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / "output"
        out.write_text("")
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "RUNNER_OS": runner_os,
               "ImageOS": "ubuntu20", "GITHUB_OUTPUT": str(out)}
        subprocess.run(["bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "-c", key_script or ""],
                       env=env, check=True, cwd=d)
        written = [ln for ln in out.read_text().splitlines() if ln.startswith("key=")]
    if len(written) != 1:
        raise RuntimeError(f"key step wrote {len(written)} key= lines for RUNNER_OS={runner_os}")
    return written[0][len("key="):]


print(f"ci.yml: {ci_path}")
print("apt-key run:")
for ln in key_script.splitlines():
    print(f"  | {ln}")
print(f"cache key expression: {primary_expr}")
print(f"restore-keys: {restore_keys}")
if primary_expr != "${{ steps.apt-key.outputs.key }}":
    failures.append(f"cache key is {primary_expr!r}, not the apt-key step output")

keys: dict[str, str] = {}
for runner_os in ("Linux", "linux"):
    keys[runner_os] = build_key(runner_os)
    print(f"RUNNER_OS={runner_os}: key={keys[runner_os]}")

if keys["Linux"] != keys["linux"]:
    failures.append(f"key depends on RUNNER_OS casing: {keys['Linux']!r} vs {keys['linux']!r}")
for runner_os, key in keys.items():
    if key != saved_key:
        failures.append(f"RUNNER_OS={runner_os} builds {key!r}, saved cache key is {saved_key!r}")

if saved_prefix not in restore_keys:
    failures.append(f"restore-keys {restore_keys} do not list the lowercase prefix {saved_prefix!r}")
for rk in restore_keys:
    if "${{" in rk:
        failures.append(f"restore-key {rk!r} is an expression whose casing follows the runner")

if failures:
    for f in failures:
        print(f"FAIL: {f}")
    print(f"RESULT: FAIL ({len(failures)} problem(s))")
    sys.exit(1)
print("RESULT: PASS")
PY
