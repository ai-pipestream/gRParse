# What CI runs

A pull request that stands on its own goes straight to main. Those that need
testing together go into `develop`, and one pull request takes `develop` to
main for all of them ([AGENTS.md](../AGENTS.md), "Reviews and merges"). What
runs when:

| Event | Runs |
|---|---|
| Pull request into `develop`, draft or not | `compile.yml`: the server and every test are compiled and linked on the CPU toolchain, nothing is tested |
| Push to `develop` | the same compile, whose cache the next pull requests start from, and the deps seeds `develop` lacks |
| Pull request from `develop` to main | nothing while it is a draft. Once it is ready, and on each later push: every image with its tests but the arm64 CPU one, which only `publish.yml` builds, the sanitizer battery and the other jobs of `ci.yml` |
| Any other pull request to main | nothing while it is a draft, then `cpu-image` and the other short jobs of `ci.yml` |
| Push to main | `publish.yml` and the short jobs of `ci.yml` |

A pull request to main that changes the release files also runs `release.yml`
once it is no draft. Any pull request that changes the ONNX Runtime pins or
one of the three Dockerfiles, which pin OpenCV, also runs `ort-mirror.yml`, a
draft too: it puts the archives in place that the builds download. On Forgejo
any pull request with the `ci:gpu` label runs the Intel GPU gate (`gpu-gate.yml`).

A pull request whose base branch is changed gets the checks of the new base on
its next push, or when it is closed and opened again. On Forgejo, which has no
event for a draft that is made ready, so does a draft to main.

## The image builds

For a pull request that goes straight to main `cpu-image` is the required gate:
it always runs, with the models, and its ctest is the same suite the other
images run. The `cuda-image` and `openvino-image` legs run only when the PR
changes what they add, the execution-provider code and their image plumbing
(`scripts/ci-changes.sh` lists the paths; `scripts/test/ci-changes-test.sh`
pins them), or when the PR carries the `ci:full` label (it takes effect on the
next run, so add it before the push you want fully built), which runs the
sanitizer battery too. Any branch can be tested in full by hand: `gh workflow
run ci.yml --ref <branch>` and `gh workflow run sanitize.yml --ref <branch>`. A
push to main builds each image once: on GitHub `publish.yml` is the main gate
(it builds, tests and smoke-tests every leg before any tag) and `ci.yml` runs
only its non-image jobs there, while Forgejo, which skips `publish.yml`, builds
all three in `ci.yml`. A run there that main has overtaken by the time it
starts builds the CPU image only and leaves the other two to the run of the
newest commit (`scripts/ci-superseded.sh`).

CI builds the images (CUDA, CPU and OpenVINO) and then boot-proofs each runtime
stage with `scripts/smoke-test.sh`: library closure of the shipped binaries
(asked of the dynamic loader itself, so no shell is needed in the image), a
boot-to-main check that needs no GPU and no models, and the image's user
being the non-root 65532. The publish workflow runs the same gate on every
leg (CUDA amd64 and arm64, CPU amd64 and arm64, OpenVINO) against the exact digest it
pushed, before any tag exists; how a release is cut, which tags appear on
Docker Hub and the Forgejo registry, and how the compose stack pins one are
in [RELEASING.md](RELEASING.md). With models present locally (or
`SMOKE_MODELS_DIR` naming a directory that has them),
`scripts/smoke-test.sh <image> --full` additionally boots the server on the
CPU provider and streams a fixture through the bundled client.

## Fuzzing and sanitizers

Every push to main and every pull request to main that is no draft also runs a
short libFuzzer window over each in-process door that reads request bytes
(OpenCV raster decode, the compound-file walker, the content sniff, the wiki
storage parser, the base64 codec; PDFs parse in the backend service), and the
nightly tier runs them for longer.
See [fuzz/README.md](../fuzz/README.md) for the standalone fuzz project. The
`sanitize.yml` workflow runs every night on main, on the pull request from
`develop` to main and on demand, not on the pull requests that go into
`develop`: a run takes 30 to 130 minutes. A nightly one that does not pass opens
an issue. It
builds the whole test battery with `-DGRPARSE_SANITIZE=address,undefined` in
the image toolchain (the `deps` stage of `Dockerfile.cpu`) under
`docker run --cap-add SYS_PTRACE`, not inside `docker build`, whose seccomp
profile breaks LeakSanitizer, and runs it leak-checked. The `cpu-image` CI
job also fetches the pinned models (the `grparse-models` fetch stage) and
builds with `GRPARSE_TEST_REQUIRE_MODELS=1`, so the layout, table-structure,
figure-classifier and hf/1 tokenizer goldens run for every pull request to main instead of
skipping.
