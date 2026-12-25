#!/bin/sh
# Pins which runs do the expensive work of CI and which ones store what later
# runs start from. Only the workflow files say so, and a wrong line there
# fails nothing: jobs take longer, or do not run at all. Run from the repo
# root.
#   which jobs run   a table: one line for each event, read from the triggers
#                    and conditions of ci.yml, compile.yml and sanitize.yml,
#                    and that no other workflow starts for a pull request
#                    into develop or for a draft
#   compile caches   stored on main and develop only, and only with a
#                    compiled object
#   deps seeds       one leg of a kind at a time, built from the branch as it
#                    is when the leg starts
#   image names      the jobs that give them out can tell an older commit from
#                    a later one, run one at a time, and are missed when they
#                    do not run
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


def under(lines, key, indent):
    """The lines below `key:` at this indent, up to the next key there."""
    at = lines.index(" " * indent + key + ":") + 1 if " " * indent + key + ":" in lines else len(lines)
    end = at
    while end < len(lines) and lines[end].startswith(" " * (indent + 1)):
        end += 1
    return lines[at:end]


def keys_of(lines, indent):
    return [line.strip().partition(":")[0] for line in lines if line[:indent] == " " * indent and line[indent] != " "]


def jobs_of(path):
    """The jobs of a workflow file, each as the lines under its name.
    Comments are left out."""
    jobs = under(lines_of(path), "jobs", 0)
    return {name: under(jobs, name, 2) for name in keys_of(jobs, 2)}


def steps_of(job):
    """The steps of a job: the values at the step's own level, by key, and
    the whole text."""
    steps = []
    for line in under(job, "steps", 4):
        if line.startswith("      - "):
            steps.append({"text": ""})
            line = "        " + line[8:]
        steps[-1]["text"] += line + "\n"
        if line[8:9] != " ":
            key, _, value = line[8:].partition(":")
            steps[-1][key] = value.strip()
    return steps


def value(step, key):
    """What a step sets for `key` under its `with` or `env`."""
    found = [line.partition(":")[2].strip() for line in step["text"].splitlines()
             if line.startswith(f"          {key}:")]
    return found[0] if found else ""


# ---- Which jobs run.

class Context:
    """github.*, needs.*: what is not set is empty, as in an expression."""

    def __init__(self, **values):
        self.__dict__.update(values)

    def __getattr__(self, name):
        return EMPTY


class Empty(Context):
    def __bool__(self):
        return False

    def __eq__(self, other):
        return other == ""

    def __iter__(self):
        return iter(())


EMPTY = Empty()


def condition_of(job):
    for i, line in enumerate(job):
        if line == "    if: >-":
            folded = []
            for more in job[i + 1:]:
                if not more.startswith("      "):
                    break
                folded.append(more.strip())
            return " ".join(folded)
        if line.startswith("    if: "):
            return line[len("    if: "):].removeprefix("${{").removesuffix("}}").strip()
    return "true"


def holds(condition, **contexts):
    """Evaluates the part of the expression language the workflows use."""
    for theirs, ours in (("!=", "<>"), ("!", " not "), ("<>", "!="), ("&&", " and "), ("||", " or "),
                         ("labels.*.name", "labels"), ("asan-ubsan", "asan_ubsan")):
        condition = condition.replace(theirs, ours)
    return bool(eval(condition, {"__builtins__": {}}, {  # the repository's own workflow files
        "true": True, "false": False, "always": lambda: True, "contains": lambda items, item: item in list(items),
        "startsWith": lambda text, start: str(text).startswith(start), **contexts}))


def triggered(path, github, paths=()):
    """Whether the `on:` of a workflow file takes this event. A filter on the
    changed files is a problem unless `paths` says that one is expected; then
    the event is taken for one that changes them."""
    events = under(lines_of(path), "on", 0)
    if github.event_name not in keys_of(events, 2):
        return False
    filters = {}
    for line in under(events, github.event_name, 2):
        if line[4] in " -":
            continue  # an entry of a list that has a line for each
        key, _, listed = line.strip().partition(": ")
        filters[key.rstrip(":")] = [item.strip() for item in listed.strip("[]").split(",")]
    check(f"{path}: {github.event_name} has a filter this test does not know: {sorted(filters)}",
          set(filters) <= {"branches", "branches-ignore", "types", "inputs", *paths}
          or github.event_name == "schedule")
    if github.event_name in ("schedule", "workflow_dispatch"):
        return True
    if github.event_name == "pull_request" and github.action not in filters.get(
            "types", ["opened", "synchronize", "reopened"]):
        return False
    if "tags" in filters and not {"branches", "branches-ignore"} & set(filters):
        return False  # tags only; no event here is one
    branch = github.base_ref or github.ref.removeprefix("refs/heads/")
    return branch in filters.get("branches", [branch]) and branch not in filters.get("branches-ignore", [])


def jobs_that_run(path, github, device_code, battery="success", paths=()):
    ran = set()
    if triggered(path, github, paths):
        # The answer of the job `changes`, tested below.
        ep = github.event_name != "pull_request" or github.head_ref == "develop" or device_code
        for name, job in jobs_of(path).items():
            needed = [line.partition(":")[2].strip(" []") for line in job if line.startswith("    needs: ")]
            condition = condition_of(job)
            # A condition without a status function means success() as well.
            passed = all(job in ran and (job != "asan-ubsan" or battery == "success") for job in needed)
            if not passed and "always()" not in condition and "failure()" not in condition:
                continue
            needs = Context(changes=Context(result="success", outputs=Context(ep="true" if ep else "false")),
                            asan_ubsan=Context(result=battery if "asan-ubsan" in ran else "skipped"))
            if holds(condition, github=github, needs=needs, failure=lambda: needs.asan_ubsan.result == "failure"):
                ran.add(name)
    return ran


def pull_request(base, head, action="synchronize", draft=False, labels=(), server="https://github.com"):
    return Context(event_name="pull_request", action=action, base_ref=base, head_ref=head, ref="refs/pull/1/merge",
                   server_url=server, event=Context(pull_request=Context(draft=draft, labels=labels)))


def other(event_name, branch, server="https://github.com"):
    return Context(event_name=event_name, ref="refs/heads/" + branch, server_url=server)


SHORT = {"models-fetch", "demo-shell", "fuzz-smoke", "proto-contract", "eval-tests"}
CPU = SHORT | {"changes", "cpu-image"}
ALL = CPU | {"cuda-image", "cuda-image-arm64", "openvino-image"}
FORGEJO = "https://forgejo.example"
COMPILE, BATTERY, NOTHING = {"compile"}, {"asan-ubsan"}, set()
CHANGED = ("opened", "synchronize", "reopened")
TABLE = [
    row for action in CHANGED for row in (
        ("into develop, " + action, pull_request("develop", "fix", action), True, NOTHING, COMPILE, NOTHING),
        ("a draft into develop, " + action, pull_request("develop", "fix", action, draft=True), True,
         NOTHING, COMPILE, NOTHING),
        ("develop to main, a draft, " + action, pull_request("main", "develop", action, draft=True), True,
         NOTHING, NOTHING, NOTHING),
        ("one straight to main, a draft, " + action, pull_request("main", "fix", action, draft=True), True,
         NOTHING, NOTHING, NOTHING))
] + [
    row for action in (*CHANGED, "ready_for_review") for row in (
        ("develop to main, " + action, pull_request("main", "develop", action), False, ALL, NOTHING, BATTERY),
        ("one straight to main, " + action, pull_request("main", "fix", action), False, CPU, NOTHING, NOTHING))
] + [
    # what, event, changes device code, ci.yml, compile.yml, sanitize.yml
    ("develop to main, made a draft", pull_request("main", "develop", "converted_to_draft", draft=True), True,
     NOTHING, NOTHING, NOTHING),
    ("one with ci:full into develop", pull_request("develop", "fix", labels=["ci:full"]), True,
     NOTHING, COMPILE, NOTHING),
    ("a pull request into another branch", pull_request("feature", "fix"), True, NOTHING, COMPILE, NOTHING),
    ("a push to develop", other("push", "develop"), False, NOTHING, COMPILE, NOTHING),
    ("one straight to main in device code", pull_request("main", "fix"), True, ALL, NOTHING, NOTHING),
    ("one straight to main with ci:full", pull_request("main", "fix", labels=["ci:full"]), False, ALL, NOTHING, BATTERY),
    ("a push to main", other("push", "main"), False, SHORT, NOTHING, NOTHING),
    ("a push to main on Forgejo", other("push", "main", FORGEJO), False, ALL - {"cuda-image-arm64"}, NOTHING, NOTHING),
    ("a manual run", other("workflow_dispatch", "fix"), False, ALL, NOTHING, BATTERY),
    ("the night", other("schedule", "main"), False, NOTHING, NOTHING, BATTERY),
]
for what, github, device_code, *wanted in TABLE:
    for path, want in zip(("ci.yml", "compile.yml", "sanitize.yml"), wanted):
        got = jobs_that_run(".github/workflows/" + path, github, device_code)
        check(f"{what}: {path} runs {sorted(got)}, not {sorted(want)}", got == want)
check("ci.yml: cpu-image waits for a job whose answer it does not use",
      not any(line.startswith("    needs:") for line in jobs_of(".github/workflows/ci.yml")["cpu-image"]))
# A pull request that is made a draft again stops the long jobs it has
# running: the event starts a run, which cancels the one before it.
for name in ("ci.yml", "sanitize.yml"):
    path = ".github/workflows/" + name
    check(f"{path}: a pull request made a draft keeps its jobs running",
          triggered(path, pull_request("main", "develop", "converted_to_draft", draft=True))
          and "  cancel-in-progress: ${{ github.event_name == 'pull_request' }}" in lines_of(path)
          and any(line.startswith("  group: ") and "-${{ github.event.pull_request.number || github.ref }}" in line
                  for line in lines_of(path)))
# No other workflow starts a job for a pull request into develop or for a
# draft, but for the one whose archives the compile downloads. release.yml
# checks a pull request to main that is no draft.
for name in sorted(set(os.listdir(".github/workflows")) - {"ci.yml", "compile.yml", "sanitize.yml"}):
    path = ".github/workflows/" + name
    for server in ("https://github.com", FORGEJO):
        for what, base, draft, actions in (("into develop", "develop", False, CHANGED),
                                           ("a draft to main", "main", True, CHANGED),
                                           ("to main", "main", False, (*CHANGED, "ready_for_review"))):
            for action in actions:
                want = {"check"} if name == "release.yml" and what == "to main" else NOTHING
                if name == "ort-mirror.yml" and action in CHANGED and server != FORGEJO:
                    want = {"mirror"}
                github = pull_request(base, "fix", action, draft, server=server)
                got = jobs_that_run(path, github, True, paths=("paths",))
                check(f"{path}: {what}, {action} on {server} runs {sorted(got)}, not {sorted(want)}", got == want)
# A push to develop publishes no image.
for name in sorted(os.listdir(".github/workflows")):
    starts = triggered(".github/workflows/" + name, other("push", "develop"), paths=("paths", "tags"))
    check(f"{name}: a push to develop starts it is {starts}", starts == (name in ("compile.yml", "publish-deps.yml")))
# A nightly battery that fails or is stopped at the time limit is reported on
# GitHub, one somebody started by hand is not.
path = ".github/workflows/sanitize.yml"
for github, result, want in ((other("schedule", "main"), "failure", True),
                             (other("schedule", "main"), "cancelled", True),
                             (other("schedule", "main"), "success", False),
                             (other("schedule", "main", FORGEJO), "failure", False),
                             (other("workflow_dispatch", "main"), "failure", False)):
    got = "report-failure" in jobs_that_run(path, github, False, result)
    check(f"{path}: {github.event_name} on {github.server_url}, battery {result}: reported is {got}, not {want}",
          got == want)
REPORTS = {"sanitize.yml": "asan-ubsan", "publish.yml": "publish, publish-demo-shell",
           "publish-models.yml": "publish-models", "publish-deps.yml": "seed", "ort-mirror.yml": "mirror"}
for name, reported in REPORTS.items():
    job = jobs_of(".github/workflows/" + name).get("report-failure", [])
    check(f"{name}: the report cannot open an issue",
          f"    needs: [{reported}]" in job and "    runs-on: ubuntu-latest" in job
          and "      issues: write" in under(job, "permissions", 4)
          and not any(line.startswith("    continue-on-error") for line in job)
          and under(job, "steps", 4) == ["      - uses: actions/checkout@v7", "      - env:",
                                         "          GH_TOKEN: ${{ github.token }}",
                                         "        run: sh scripts/report-workflow-failure.sh"])
# A seed or a mirror that failed is reported on main. One that was cancelled
# is not: another push took its place. A job that runs into its time limit is
# cancelled too, a step that does fails it. So the step that takes the time
# has a limit of its own, ten minutes or more before the job's, which leaves
# the short steps before it their time.
for name, long_job, does in (("publish-deps.yml", "seed", "uses: docker/build-push-action@"),
                             ("ort-mirror.yml", "mirror", "run: sh scripts/mirror-ort-archives.sh ")):
    job = jobs_of(".github/workflows/" + name)[long_job]
    limits = [line.partition(":")[2].strip() for line in job if line.startswith("    timeout-minutes: ")]
    own = [step.get("timeout-minutes", "no limit") for step in steps_of(job) if does in step["text"]]
    check(f"{name}: a run stopped at its time limit opens no issue: {own} in {limits}",
          len(limits) == len(own) == 1 and own[0].isdigit() and 0 < int(own[0]) <= int(limits[0]) - 10)
for name in ("publish-deps.yml", "ort-mirror.yml"):
    for event in ("push", "schedule", "workflow_dispatch"):
        for branch, result, want in (("main", "failure", True), ("main", "cancelled", False),
                                     ("main", "success", False), ("develop", "failure", False)):
            got = holds(condition_of(jobs_of(".github/workflows/" + name)["report-failure"]),
                        github=other(event, branch), failure=lambda: result == "failure")
            check(f"{name}: {event} on {branch}, {result}: opens an issue is {got}", got == want)

# A night that fails or is stopped at its time limit is reported on GitHub.
# Without a runner for it every job is skipped, and nobody has to know.
path = ".github/workflows/nightly.yml"
report = jobs_of(path)["report"]
check(f"{path}: the report does not wait for every job",
      "    needs: [" + ", ".join(name for name in jobs_of(path) if name != "report") + "]" in report)
for github, results, want in ((other("schedule", "main"), ("success", "failure", "success"), True),
                              (other("schedule", "main"), ("cancelled", "success", "success"), True),
                              (other("schedule", "main"), ("success", "success", "success"), False),
                              (other("schedule", "main"), ("skipped", "skipped", "skipped"), False),
                              (other("schedule", "main", FORGEJO), ("failure", "cancelled", "failure"), False),
                              (other("workflow_dispatch", "main"), ("failure", "cancelled", "failure"), False)):
    condition = condition_of(report)
    # Without a status function GitHub adds success() to a condition.
    passed = all(result in ("success", "skipped") for result in results)
    got = (passed or "always()" in condition or "failure()" in condition) and holds(
        condition.replace("needs.*.result", "results"), github=github, results=results,
        failure=lambda: "failure" in results)
    check(f"{path}: {github.event_name} on {github.server_url}, {results}: reported is {got}, not {want}", got == want)

# The step that answers whether the device images are built, run as the
# runner runs it, for a pull request that changes nothing.
path = ".github/workflows/ci.yml"
changes = jobs_of(path)["changes"]
check(f"{path}: the answer does not leave the job", "      ep: ${{ steps.diff.outputs.ep }}" in changes)
step = next(s for s in steps_of(changes) if s.get("id") == "diff")
check(f"{path}: the images do not ask for develop", "DEVELOP: ${{ github.head_ref == 'develop' }}\n" in step["text"])
script = step["text"].partition("        run: |\n")[2]
git_dir = subprocess.run(["git", "rev-parse", "--absolute-git-dir"], check=True, capture_output=True,
                         text=True).stdout.strip()
for base, develop, want in (("HEAD", "false", ["ep=false"]), ("HEAD", "true", ["ep=true"]),
                            ("", "false", ["ep=true"]), ("no-such-commit", "false", "a failure")):
    with tempfile.TemporaryDirectory() as work:
        os.symlink(os.path.abspath("scripts"), work + "/scripts")
        ran = subprocess.run(["bash", "-e", "-c", script], cwd=work, capture_output=True, text=True, env={
            **os.environ, "GIT_DIR": git_dir, "GITHUB_OUTPUT": work + "/output", "BASE_SHA": base, "DEVELOP": develop})
        said = lines_of(work + "/output") if ran.returncode == 0 else "a failure"
    check(f"{path}: base '{base}', from develop {develop}: {said}, not {want}: {ran.stderr}", said == want)

# The compile check fails when the compile does, and stops before the tests,
# in the stage that can.
path = ".github/workflows/compile.yml"
job = jobs_of(path)["compile"]
step = next((s for s in steps_of(job) if "docker build" in s["text"]), {"text": ""})
check(f"{path}: a failed compile can pass", not {"if", "continue-on-error"} & (set(step) | set(keys_of(job, 4)))
      and not set("|;&") & set(step["text"].partition(" run: ")[2].removeprefix("|\n")))
# A fork gets no secrets, and the login fails without them.
logins = [s for s in steps_of(job) if "docker/login-action" in s.get("uses", "")]
check(f"{path}: a pull request from a fork fails at the login",
      [s.get("if") for s in logins] == ["${{ github.event.pull_request.head.repo.fork != true }}"])
check(f"{path}: a merge into develop can take the run of the one before it",
      "  group: compile-${{ github.event.pull_request.number || github.sha }}" in lines_of(path))
with open("Dockerfile.cpu", encoding="utf-8") as text:
    dockerfile = text.read()
stage = dockerfile.partition(" AS compiled\n")[2].partition("\nFROM ")[0]
check("compile.yml: builds more than the compile", "--target compiled " in step["text"]
      and "--build-arg GRPARSE_COMPILE_ONLY=1 " in step["text"])
check("Dockerfile.cpu: the compile check does not stop between the compile and the tests",
      -1 < stage.find("ARG GRPARSE_COMPILE_ONLY=0\n") < stage.find("-DGRPARSE_WERROR=ON ")
      < stage.find(" --target grparse-server grparse-stream-client grparse-embed-text grparse-tests ")
      < stage.find('if [ "$GRPARSE_COMPILE_ONLY" = 1 ]; then exit 0; fi') < stage.find("ctest --test-dir /build"))

# ---- Every compile cache: the step before the one that stores it copies it
# out, on one branch, and says whether it holds a compiled object. The
# sanitizer's own is pinned in run-sanitizer-shards-test.sh.
for path, jobs_with_cache, branch in (("ci.yml", 4, "main"), ("publish.yml", 1, "main"), ("compile.yml", 1, "develop")):
    stored = 0
    for name, job in jobs_of(".github/workflows/" + path).items():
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
            github_only = name == "cuda-image-arm64" or path == "publish.yml"
            check(f"{path} {name}: copies a compile cache out off {branch}, or off GitHub",
                  before.get("if") == "${{ " + ("" if github_only else "github.server_url == 'https://github.com' && ")
                  + f"github.ref == 'refs/heads/{branch}' }}}}")
            key, prefix = value(step, "key"), ""
            for restore in steps:
                if "actions/cache/restore" in restore.get("uses", "") and value(restore, "key") == key:
                    prefix = value(restore, "restore-keys")
            check(f"{path} {name}: a later run does not find the compile cache {key}",
                  prefix.startswith("ccache-") and prefix.endswith("-") and key.startswith(prefix))
    check(f"{path}: {stored} jobs store a compile cache, not {jobs_with_cache}", stored == jobs_with_cache)

# ---- The names of the images: `latest` stays when it holds a later commit,
# which a run can only tell in a clone with its history, from the commit each
# image says it was built from, and while no other run names an image: the jobs
# that do share a group for all branches and tags, one for each image.
ASKS = {"publish.yml": ('publish-manifests.sh --revision "$GITHUB_SHA" ',
                        {"publish": "name-${{ matrix.variant }}", "publish-demo-shell": "name-demo-shell"}),
        "publish-models.yml": ('/latest-stays.sh "$repo:latest" "$GITHUB_SHA")',
                               {"publish-models": "name-models"})}
with open("CMakeLists.txt", encoding="utf-8") as text:
    VERSION = next(line for line in text if line.startswith("project(")).partition("VERSION ")[2].split()[0]
for name, (asks, jobs) in ASKS.items():
    path = ".github/workflows/" + name
    naming = [job for job, lines in jobs_of(path).items() if any(asks in line for line in lines)]
    check(f"{path}: {naming} ask before they name an image, not {list(jobs)}", naming == list(jobs))
    for job, group in jobs.items():
        check(f"{path} {job}: another run can name an image between its question and its push",
              under(jobs_of(path)[job], "concurrency", 4) == [
                  "      group: " + group, "      cancel-in-progress: false"])
        check(f"{path} {job}: cannot tell an older commit from a later one",
              "          fetch-depth: 0" in jobs_of(path)[job])
    pushes = [(job, step["text"]) for job, lines in jobs_of(path).items() for step in steps_of(lines)
              if "docker/build-push-action" in step["text"]
              and ("push=true" in step["text"] or "push: true" in step["text"])]
    check(f"{path}: {len(pushes)} steps push an image, not {len(jobs)}", len(pushes) == len(jobs))
    for job, text in pushes:
        check(f"{path} {job}: the image does not say from which commit it is",
              "org.opencontainers.image.revision=${{ github.sha }}\n" in text)
    # Main opens an issue when an image did not get its name, also when the job
    # was cancelled while it waited.
    condition = condition_of(jobs_of(path).get("report-failure", [])).replace("needs.*.result", "results")
    check(f"{path}: a job that did not succeed keeps the report from starting", condition.startswith("always() && "))
    for ref, server, results, want in (("refs/heads/main", "https://github.com", ["success"], False),
                                       ("refs/heads/main", "https://github.com", ["cancelled"], True),
                                       ("refs/heads/main", "https://github.com", ["failure", "success"], True),
                                       ("refs/heads/main", FORGEJO, ["failure", "cancelled"], False),
                                       ("refs/tags/v" + VERSION, "https://github.com", ["failure"], False)):
        got = holds(condition, github=Context(ref=ref, server_url=server), results=results,
                    failure=lambda: "failure" in results)
        check(f"{path}: {results} on {ref} of {server} opens an issue is {got}", got == want)
    # Runs of main wait for each other, and those of a tag on their own: the
    # next push to main would take the place of one that waits.
    check(f"{path}: main and the tags share a line", under(lines_of(path), "concurrency", 0) == [
        "  group: " + name.removesuffix(".yml") + "-${{ github.ref }}", "  cancel-in-progress: false"])
    check(f"{path}: a release tag starts no run", "    tags: ['v*']" in under(under(lines_of(path), "on", 0), "push", 2)
          and not any("github.ref" in condition_of(jobs_of(path)[job]) for job in jobs))
    # The step that takes the version refuses a branch, whose image would
    # take `latest` from main's. Run as the runner runs it.
    step = next(s for job in jobs_of(path).values() for s in steps_of(job) if "GITHUB_REF" in s["text"])
    for ref, good in (("refs/heads/main", True), ("refs/tags/v" + VERSION, True), ("refs/heads/develop", False),
                      ("refs/heads/main-2", False), ("refs/tags/nightly", False)):
        ran = subprocess.run(["bash", "-e", "-c", step["text"].partition("        run: |\n")[2]], capture_output=True,
                             text=True, env={**os.environ, "GITHUB_REF": ref, "GITHUB_REF_NAME": ref.split("/", 2)[2],
                                             "GITHUB_OUTPUT": os.devnull, "INPUT_VERSION": ""})
        check(f"{path}: publishes for {ref} is {ran.returncode == 0}: {ran.stderr}", (ran.returncode == 0) == good)

# The step that chooses the names of the models image, run as the runner runs
# it, with a stand-in for the script that asks.
path = ".github/workflows/publish-models.yml"
steps = steps_of(jobs_of(path)["publish-models"])
step = next(s for s in steps if s.get("id") == "tags")
check(f"{path}: the push does not take the names that were chosen", any(
    s.get("if") == "${{ steps.tags.outputs.tags != '' }}" and value(s, "tags") == "${{ steps.tags.outputs.tags }}"
    and value(s, "push") == "true" for s in steps))
HUB, FORGE = "docker.io/pipestreamai/grparse-models:", "git.rokkon.com/ai-pipestream/grparse-models:"
for stays, version, token, want in (
        ("", "", "t", [HUB + "latest", FORGE + "latest"]), ("", "1.2.3", "", [HUB + "latest", HUB + "1.2.3"]),
        (HUB + "latest", "1.2.3", "t", [HUB + "1.2.3", FORGE + "latest", FORGE + "1.2.3"]),
        (HUB + "latest", "", "", []), ("an error", "1.2.3", "t", "a failure")):
    with tempfile.TemporaryDirectory() as work:
        os.mkdir(work + "/scripts")
        with open(work + "/scripts/latest-stays.sh", "w", encoding="utf-8") as text:
            text.write('#!/bin/sh\n[ "$2" = a-commit ] && [ "$STAYS" != "an error" ] || exit 1\n'
                       '[ "$1" != "$STAYS" ] || echo a reason\n')
        os.chmod(work + "/scripts/latest-stays.sh", 0o755)
        ran = subprocess.run(["bash", "-e", "-c", step["text"].partition("        run: |\n")[2]], cwd=work,
                             capture_output=True, text=True, env={
                                 **os.environ, "STAYS": stays, "VERSION": version, "CICD_TOKEN": token,
                                 "GITHUB_SHA": "a-commit", "GITHUB_OUTPUT": work + "/output"})
        said = [name for line in lines_of(work + "/output") for name in line.removeprefix("tags=").split(",") if name] \
            if ran.returncode == 0 else "a failure"
    check(f"{path}: '{stays}' stays, version '{version}': {said}, not {want}: {ran.stderr}", said == want)

# ---- The seeds: legs of a kind wait for each other, none is stopped half
# way, and a push builds what its branch needs now, whichever run it belongs
# to.
path = ".github/workflows/publish-deps.yml"
check(f"{path}: not on every push to main and develop that touches a seed input",
      under(under(lines_of(path), "on", 0), "push", 2)[0] == "    branches: [main, develop]")
seed = jobs_of(path)["seed"]
check(f"{path}: the legs of a kind do not wait for each other", under(seed, "concurrency", 4) == [
    "      group: seed-${{ matrix.flavor }}-${{ matrix.arch }}-${{ github.event_name }}-${{ github.ref }}",
    "      cancel-in-progress: false"])
steps = steps_of(seed)
check(f"{path}: a push does not build its branch's seed", "actions/checkout" in steps[0].get("uses", "") and
      "ref: ${{ github.event_name == 'push' && github.ref || github.sha }}\n" in steps[0]["text"])
check(f"{path}: a seed names another commit than the one it was built from",
      any("org.opencontainers.image.revision=${{ steps.seed.outputs.revision }}\n" in step["text"] for step in steps))

for problem in problems:
    print("FAIL:", problem, file=sys.stderr)
print("ci-wiring-test:", "failed" if problems else "ok")
sys.exit(bool(problems))
PY
