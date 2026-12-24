#!/bin/sh
# Pins which runs do the expensive work of CI and which ones store what later
# runs start from. Only the workflow files say so, and a wrong line there
# fails nothing: the jobs just take longer. Run from the repo root.
#   compile caches   stored on main only, and only with a compiled object
#   deps seeds       one leg of a kind at a time, built from main as it is
#   a batch          builds every image and runs the sanitizer battery
set -eu

python3 - <<'PY'
import os
import subprocess
import sys
import tempfile

problems = []


def check(what, good):
    if not good:
        problems.append(what)


def lines_of(path):
    with open(path, encoding="utf-8") as text:
        return [line for line in text.read().splitlines() if line.strip()[:1] not in ("", "#")]


def jobs_of(path):
    """The jobs of a workflow file, each as the lines under its name.
    Comments are left out."""
    jobs, job, seen = {}, None, False
    for line in lines_of(path):
        if line == "jobs:":
            seen = True
        elif seen and line[:2] == "  " and line[2:3] != " ":
            job = line.strip().rstrip(":")
            jobs[job] = []
        elif job:
            jobs[job].append(line)
    return jobs


def steps_of(job):
    """The steps of a job: the values at the step's own level, by key, and
    the whole text."""
    steps = []
    for line in job:
        if line.startswith("      - "):
            steps.append({"text": ""})
            line = "        " + line[8:]
        if not steps:
            continue
        steps[-1]["text"] += line + "\n"
        if line[:8] == " " * 8 and line[8:9] != " ":
            key, _, value = line[8:].partition(":")
            steps[-1][key] = value.strip()
    return steps


def value(step, key):
    """What a step sets for `key` under its `with` or `env`."""
    found = [line.partition(":")[2].strip() for line in step["text"].splitlines()
             if line.startswith(f"          {key}:")]
    return found[0] if found else ""


# Every compile cache: the step before the one that stores it copies it out,
# on main, and says whether it holds a compiled object. The sanitizer's own
# is pinned in run-sanitizer-shards-test.sh.
for path, jobs_with_cache in ((".github/workflows/ci.yml", 4), (".github/workflows/publish.yml", 1)):
    stored = 0
    for name, job in jobs_of(path).items():
        steps = steps_of(job)
        for before, step in zip(steps, steps[1:]):
            if "actions/cache/save" not in step.get("uses", "") or "key: ccache-" not in step["text"]:
                continue
            stored += 1
            check(f"{path} {name}: stores a compile cache without asking whether it was kept",
                  step.get("if") == "${{ steps.compile-cache.outputs.kept == 'true' }}")
            check(f"{path} {name}: the step before the store is not the one that sets `kept`",
                  before.get("id") == "compile-cache" and "ccache-mount.sh save" in before.get("run", ""))
            # Two of the jobs run on GitHub only, and say so elsewhere.
            github_only = name == "cuda-image-arm64" or path.endswith("publish.yml")
            check(f"{path} {name}: copies a compile cache out off main, or off GitHub",
                  before.get("if") == "${{ " + ("" if github_only else "github.server_url == 'https://github.com' && ")
                  + "github.ref == 'refs/heads/main' }}")
            key, prefix = value(step, "key"), ""
            for restore in steps:
                if "actions/cache/restore" in restore.get("uses", "") and value(restore, "key") == key:
                    prefix = value(restore, "restore-keys")
            check(f"{path} {name}: a later run does not find the compile cache {key}",
                  prefix.startswith("ccache-") and prefix.endswith("-") and key.startswith(prefix))
    check(f"{path}: {stored} jobs store a compile cache, not {jobs_with_cache}", stored == jobs_with_cache)

# The seeds: legs of a kind wait for each other, none is stopped half way,
# and a push builds what main needs now, whichever run it belongs to.
path = ".github/workflows/publish-deps.yml"
seed = jobs_of(path)["seed"]
at = seed.index("    concurrency:") if "    concurrency:" in seed else len(seed)
check(f"{path}: the legs of a kind do not wait for each other", seed[at + 1:at + 3] == [
    "      group: seed-${{ matrix.flavor }}-${{ matrix.arch }}-${{ github.event_name }}-${{ github.ref }}",
    "      cancel-in-progress: false"])
steps = steps_of(seed)
check(f"{path}: a push does not build main's seed", "actions/checkout" in steps[0].get("uses", "") and
      "ref: ${{ github.event_name == 'push' && 'refs/heads/main' || github.sha }}\n" in steps[0]["text"])
check(f"{path}: a seed names another commit than the one it was built from",
      any("org.opencontainers.image.revision=${{ steps.seed.outputs.revision }}\n" in step["text"] for step in steps))

# A batch: the step that chooses the images, run as the runner runs it, for a
# pull request that changes nothing, and the sanitizer job's condition.
batch = "startsWith(github.head_ref, 'batch/')"
path = ".github/workflows/ci.yml"
step = next(s for s in steps_of(jobs_of(path)["changes"]) if s.get("id") == "diff")
check(f"{path}: the images do not ask for a batch", "BATCH: ${{ " + batch + " }}\n" in step["text"])
script = step["text"].partition("        run: |\n")[2]
git_dir = subprocess.run(["git", "rev-parse", "--absolute-git-dir"], check=True, capture_output=True,
                         text=True).stdout.strip()
for base, is_batch, want in (("HEAD", "false", ["ep=false"]), ("HEAD", "true", ["ep=true"]),
                             ("", "false", ["ep=true"]), ("no-such-commit", "false", "a failure")):
    with tempfile.TemporaryDirectory() as work:
        os.symlink(os.path.abspath("scripts"), work + "/scripts")
        ran = subprocess.run(["bash", "-e", "-c", script], cwd=work, capture_output=True, text=True, env={
            **os.environ, "GIT_DIR": git_dir, "GITHUB_OUTPUT": work + "/output", "BASE_SHA": base, "BATCH": is_batch})
        said = lines_of(work + "/output") if ran.returncode == 0 else "a failure"
    check(f"{path}: base '{base}' and batch {is_batch} give {said}, not {want}: {ran.stderr}", said == want)
jobs = jobs_of(path)
check(f"{path}: the answer does not leave the job", "      ep: ${{ steps.diff.outputs.ep }}" in jobs["changes"])
for name in ("cuda-image", "cuda-image-arm64", "openvino-image"):
    job = "\n".join(jobs[name])
    check(f"{path} {name}: does not follow the answer", "    needs: changes\n" in job and
          """      needs.changes.result == 'success' && (
      needs.changes.outputs.ep == 'true' ||
      github.event_name != 'pull_request' ||
      contains(github.event.pull_request.labels.*.name, 'ci:full'))
""" in job)
check(f"{path} cpu-image: waits for another job", not any(line.startswith("    needs:") for line in jobs["cpu-image"]))

path = ".github/workflows/sanitize.yml"
lines = lines_of(path)
check(f"{path}: not asked for every pull request, so a batch can miss it",
      not lines[lines.index("  pull_request:") + 1].startswith("   "))
jobs = jobs_of(path)
job = "\n".join(jobs["asan-ubsan"])
check(f"{path}: the battery does not run once per batch", """    if: >-
      github.event_name != 'pull_request' ||
      startsWith(github.head_ref, 'batch/') ||
      contains(github.event.pull_request.labels.*.name, 'ci:full')
""" in job)

job = "\n".join(jobs.get("report-failure", []))
check(f"{path}: nobody is told when the nightly battery does not pass", """    if: >-
      always() && needs.asan-ubsan.result != 'success' &&
      github.event_name == 'schedule' && github.server_url == 'https://github.com'
""" in job and all(line in job for line in (
    "    needs: [asan-ubsan]\n", "      issues: write\n      contents: read\n",
    "          GH_TOKEN: ${{ github.token }}\n", "        run: sh scripts/report-workflow-failure.sh")))

for problem in problems:
    print("FAIL:", problem, file=sys.stderr)
print("ci-wiring-test:", "failed" if problems else "ok")
sys.exit(bool(problems))
PY
