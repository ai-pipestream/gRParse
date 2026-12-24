# Published-image Compose portability

This is the supported path for running the published parser stack without
sibling checkouts. It uses the existing `compose.stack.yaml` base and its
overlays; do not use `--build`. The `image:` entries are the published
`pipestreamai/*` images, and the demo-shell image already contains the peer
protobufs it needs. `compose.stack.standalone.yaml` only replaces the ASR
weights bind path for a checkout-free host.

Run `scripts/compose-preflight.sh` first. It is config-only: it validates the
overlay combinations below and does not pull, start, stop, or inspect a
container. Runtime checks are intentionally separate and require an existing
gRPC endpoint:

```sh
scripts/compose-preflight.sh
scripts/compose-preflight.sh --runtime --target localhost:50051
```

The runtime form uses the checked-in protobuf contract to call `Health`,
`GetServiceInfo`, both synchronous chunk endpoints, and the existing
`grparse-stream-client` for a streamed fixture. It requires `grpcurl`, the
client binary (or `GRPARSE_STREAM_CLIENT`), and `timeout` (`gtimeout` from
coreutils on macOS). It neither creates nor restarts anything. The current
published `ParseService` contract has no embedding RPC, so the script reports
embedding checks as skipped. This lane does not make a claim about the pending
`local-embeddings` work.

## Common setup

Use a single fleet release only after every service has published that tag.
`STACK_TAG=0.2.0` is a fleet-wide assumption, not a gRParse-only version pin;
leave it unset to use `latest`. Models are required. The model overlay avoids
a host `models/` directory by using the verified `pipestreamai/grparse-models`
init image.

```sh
export STACK_TAG=0.2.0             # optional; only a coordinated fleet tag
docker compose -f compose.stack.yaml \
  -f compose.stack.cpu.yaml \
  -f compose.stack.standalone.yaml \
  -f compose.stack.models.yaml up
```

The last overlay must be `compose.stack.models.yaml`; it replaces the base
`./models:/models` bind mount. Add `compose.stack.expose-grpc.yaml` only when
an external client needs plaintext gRPC on trusted networks. Core operation
needs no sibling checkout. The optional `heavy` ASR profile additionally needs
Whisper weights at `./protos/grpc-asr/models`; the `parsers`, `calamine`,
`pdf-backends` (grpc-qparse) and `poppler` (the GPL grpc-poppler) profiles
add their named collectors/backends. The core profile already runs
grpc-pdfium, the PDF backend gRParse reads every PDF through. The base's
collector target variables are deliberately wired to profile services, so
requesting a format whose profile is down fails loudly.

## VLM server

Formula, chart and picture enrichment (grpc-enrich) and the VLM pipeline
(grpc-vlm-convert), both in the `heavy` profile, call a vision language
model over HTTP, and they use different models. `compose.stack.vlm.yaml`
runs the one enrich uses inside the stack: llama.cpp serving
Qwen2.5-VL-7B-Instruct, with the weights (5.5 GB)
downloaded once from a pinned Hugging Face revision into a volume and
checked by sha256 before the server starts. Chart tables are off in the
stack by default (`GRPARSE_CHART_EXTRACTION=off`): Qwen answered 0 of 12
chart images in `eval/chart_derender`, so a request has to ask for them or
the deployment has to export `GRPARSE_CHART_EXTRACTION=on` next to a server
that passes that run. Layer it anywhere after the
base file and name the profile for the host's GPU:

```sh
docker compose -f compose.stack.yaml -f compose.stack.standalone.yaml \
  -f compose.stack.vlm.yaml -f compose.stack.models.yaml \
  --profile heavy --profile vlm-nvidia up
docker compose -f compose.stack.yaml -f compose.stack.openvino.yaml \
  -f compose.stack.standalone.yaml -f compose.stack.vlm.yaml \
  -f compose.stack.models.yaml --profile heavy --profile vlm-intel up
```

There is no CPU profile, and the server refuses to start when its GPU is
not there. Without the overlay, export `ENRICH_VLM_URL` for a server
elsewhere; with neither, enrichment requests fail and say so.

Page conversion uses Granite Docling v2 2B, which the stack cannot serve
yet: there is no published image or model export for it (#543). Export
`VLM_ENDPOINT` for a server that has it; unset, a VLM pipeline request
fails `FAILED_PRECONDITION`.
The overlay has been validated as configuration only. It has not been run
on an NVIDIA or an Intel host yet.

## ASR weights

`compose.stack.asr.yaml` gives grpc-asr (in the `heavy` profile) its whisper
weights from a volume: a one-shot service downloads them from a pinned
Hugging Face revision and checks each sha256 before asr starts. Use it in
place of `compose.stack.standalone.yaml`, which needs the weights in a host
directory. The default is whisper `base`; the overlay's header says how to
load others. The image and device still come from the base file (CUDA), the
OpenVINO overlay (Intel GPU, whole graph on the device) or the CPU overlay.

## One file per GPU host

`scripts/single-compose.py` with `nvidia`, `intel` or `jetson` renders the
overlays above into one file that needs nothing beside it: no checkout, no
host directories, no profile flags. Every release attaches all three as
`compose.nvidia.yaml`, `compose.intel.yaml` and `compose.jetson.yaml`,
pinned to that release.

```sh
docker compose -f compose.nvidia.yaml up -d     # NVIDIA GPU
docker compose -f compose.intel.yaml up -d      # Intel Arc GPU
docker compose -f compose.jetson.yaml up -d     # Jetson Orin Nano, 8 GB
```

The demo shell answers on host port 8080 and gRPC on 127.0.0.1:50051.
When a port is taken, `GRPARSE_HTTP_PORT` and `GRPARSE_GRPC_PORT` move
them.

The files are generated, never edited: change an overlay and render again
(`scripts/test/single-compose-test.sh` checks all three). They start every
parser, both PDF backends of the default stack, enrich, vlm-convert, the
VLM server, ASR and the models volumes. grpc-poppler stays behind
`--profile poppler`. The runs of the NVIDIA and the Intel file on real hosts
are in #492.

The Jetson file has no VLM server, because the board has no room for one,
runs speech on the CPU, and gives every service a memory limit.
[JETSON.md](JETSON.md) says what runs on the board, what it needs, and what
to run on a PC.

## Platform recipes

| Host | Overlay order and expected accelerator | Status |
| --- | --- | --- |
| macOS, Apple Silicon | `base`, `cpu`, `standalone`, `models` | Native arm64 CPU, PDF backends included. Do not add OpenVINO. |
| macOS, Intel | `base`, `cpu`, `standalone`, `models` | CPU only. Docker Desktop supports both Mac architectures, but this stack has no macOS GPU overlay. |
| Linux amd64, CPU | `base`, `cpu`, `standalone`, `models` | CPU. |
| Linux amd64, NVIDIA | `base`, `standalone`, `models` | CUDA image, existing `gpus: all` setting. Validate the host NVIDIA container runtime before startup. |
| Jetson Orin Nano, 8 GB, JetPack 7 | `base`, `asr`, `models`, `jetson` | CUDA image, speech on the CPU. Run on the board, see [JETSON.md](JETSON.md). |
| Linux amd64, Intel GPU | `base`, `openvino`, `standalone`, `models` | OpenVINO through `/dev/dri`; set `GRPARSE_RENDER_GID` to the render-node group if it is not `990`. |
| Windows Docker Desktop/WSL2, CPU | Run from a WSL2 distribution: `base`, `cpu`, `standalone`, `models` | CPU. |
| Windows Docker Desktop/WSL2, NVIDIA | Run from WSL2: `base`, `standalone`, `models` | CUDA when Docker's NVIDIA GPU-PV prerequisites pass. |
| Windows Docker Desktop/WSL2, Intel GPU | No recipe | **Not run and unsupported by this Compose overlay.** It passes `/dev/dri`, while Intel's WSL2 container guidance uses `/dev/dxg` and `/usr/lib/wsl`; do not infer support from Linux OpenVINO settings. |

The Windows NVIDIA path is limited to Docker Desktop's WSL2 backend and an
NVIDIA GPU with a WSL-capable driver. Docker documents that GPU support there
as NVIDIA GPU-PV, while its macOS installation documentation only describes
the Intel and Apple-silicon desktop variants. OpenVINO documents a distinct
WSL2 GPU container path using `/dev/dxg` rather than this repository's Linux
`/dev/dri` overlay. These are preparation notes, not machine test results:
macOS and Windows runtime tests were **not run** for this change.

Sources: [Docker Desktop GPU support on Windows](https://docs.docker.com/desktop/features/gpu/), [Docker Desktop for Mac](https://docs.docker.com/desktop/setup/install/mac-install/), [OpenVINO Docker installation](https://docs.openvino.ai/2026/get-started/install-openvino/install-openvino-docker-linux.html), and [OpenVINO WSL2 GPU device guidance](https://docs.openvino.ai/2023.3/ovms_docs_target_devices.html).

## Scope and validation

`scripts/compose-preflight.sh` validates base, CPU, OpenVINO, Jetson, arm64
CPU, model-init, standalone, and gRPC-exposure combinations with `docker compose
config --quiet`. It does not validate image availability, GPU drivers, model
downloads, a Compose lifecycle, or an endpoint. Those are runtime concerns;
record their command and exit status separately when a designated machine is
available.
