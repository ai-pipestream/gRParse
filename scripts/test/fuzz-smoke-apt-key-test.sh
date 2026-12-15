
#!/bin/sh
# Pins the fuzz-smoke apt cache key in .github/workflows/ci.yml against
# RUNNER_OS casing. Run from the repository root; stdlib Python only.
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
import subprocess
import sys
import tempfile
from pathlib import Path

import yaml

ci_path = Path(sys.argv[1])
doc = yaml.safe_load(ci_path.read_text())
job = doc["jobs"]["fuzz-smoke"]
steps = job["steps"]

key_steps = [s for s in steps if s.get("id") == "apt-key"]
cache_steps = [s for s in steps if str(s.get("uses", "")).startswith("actions/cache")
               and "fuzz-smoke-apt-archives" in str(s.get("with", {}).get("path", ""))]
if len(key_steps) != 1 or len(cache_steps) != 1:
    print(f"FAIL: expected one apt-key step and one apt cache step in {ci_path}, "
          f"found {len(key_steps)} and {len(cache_steps)}")
    sys.exit(1)
key_script: str = key_steps[0]["run"]
cache_with = cache_steps[0]["with"]
primary_expr: str = str(cache_with["key"]).strip()
restore_keys: list[str] = [line.strip() for line in str(cache_with.get("restore-keys", "")).splitlines() if line.strip()]

# The key main saved and job 45759 restored (ImageOS=ubuntu20, ImageVersion unset).
saved_key = "fuzz-smoke-apt-v1-linux-ubuntu20-"
saved_prefix = "fuzz-smoke-apt-v1-linux-"

failures: list[str] = []


def build_key(runner_os: str) -> str:
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / "output"
        out.write_text("")
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "RUNNER_OS": runner_os,
               "ImageOS": "ubuntu20", "GITHUB_OUTPUT": str(out)}
        subprocess.run(["bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "-c", key_script],
                       env=env, check=True, cwd=d)
        lines = [ln for ln in out.read_text().splitlines() if ln.startswith("key=")]
    if len(lines) != 1:
        raise RuntimeError(f"key step wrote {len(lines)} key= lines for RUNNER_OS={runner_os}")
    return lines[0][len("key="):]


print(f"ci.yml: {ci_path}")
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
