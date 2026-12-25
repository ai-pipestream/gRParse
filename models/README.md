# Model files

gRParse loads its models from `GRPARSE_MODELS_DIR` (`/models` in the images;
`compose.yaml` and `compose.stack.yaml` bind-mount this directory there).
Only `README.md` and `MANIFEST` are tracked; the model files are fetched.

## Getting the files

`MANIFEST` lists every file the server can load: sha256, byte size, group,
license and upstream URL. `scripts/fetch-models.sh` reads it, downloads
what is selected, derives the figure classifier from its published export
and the table model's split graphs from `slanet_plus.onnx`, and keeps a file
only when its sha256 matches. Files already in place with
the right hash are skipped, so re-running is cheap and a stopped download
resumes.

```bash
scripts/fetch-models.sh                        # into ./models: OCR set, heron layout, table, figure
scripts/fetch-models.sh --layout all           # add the picodet layout detector
scripts/fetch-models.sh --tokenizer            # add the files the chunker counts tokens with
scripts/fetch-models.sh --dir /srv/models      # anywhere else
scripts/fetch-models.sh --verify               # check a directory; exit 1 names every mismatch
scripts/fetch-models-test.sh                   # offline self-test of the script (file:// stand-ins)
```

`--verify` touches nothing: it exits 0 when every present file matches the
manifest and the four OCR files are present; any other file that is absent
is listed as such. The server needs more than the script insists on: with
its default settings it also refuses to start without the selected layout
model, `slanet_plus.onnx` and `figure_classifier.onnx`, and each of those
three is only optional to a deployment that switches its pass off
(`GRPARSE_LAYOUT=off`, `GRPARSE_TABLE_STRUCTURE=off`,
`GRPARSE_FIGURE_CLASSES=off`).
The figure classifier patch step needs python with the `onnx` module; the
script uses `uv run --with onnx --with onnxruntime --with numpy python`
when `uv` is installed and plain `python3` otherwise (failing with the
missing module's name), or whatever `FETCH_MODELS_PYTHON` names.

The same files ship as an image, `pipestreamai/grparse-models`
(`Dockerfile.models`, built by `.github/workflows/publish-models.yml`): the
fetched, verified, patched set under `/models`, and an entrypoint that
copies it into a volume passed as the target directory. The
`compose.stack.models.yaml` overlay runs it as an init container that fills
the `grparse-models` volume before gRParse starts; by hand:

```bash
docker run --rm -v grparse-models:/target pipestreamai/grparse-models:latest
docker run --rm -v grparse-models:/models:ro -e GRPARSE_ORT_EP=cpu -p 50051:50051 pipestreamai/grparse:latest-cpu
```

The published image carries the heron layout detector; `--build-arg
MODELS_LAYOUT=all` (or `picodet`) and `--build-arg MODELS_TOKENIZER=1`
change what a local build bakes in.

Upgrading a model means a new line in `MANIFEST` (hash the file you
verified the server with, never a hash copied from a web page), the notes
below, and the fixtures whose goldens it produced.

## OCR (required)

RapidOcrOnnx-compatible PP-OCRv3 set, Apache-2.0, from the RapidOCR model
zoo on HuggingFace (`SWHL/RapidOCR`); the dictionary is the one in the
[RapidOcrOnnx](https://github.com/RapidAI/RapidOcrOnnx) repository. Keep
the four matched: the recognizer's output indexes this dictionary.

- `ch_PP-OCRv3_det_infer.onnx` (detection)
- `ch_ppocr_mobile_v2.0_cls_infer.onnx` (angle classifier)
- `ch_PP-OCRv3_rec_infer.onnx` (recognition)
- `ppocr_keys_v1.txt` (dictionary)

## Layout (required unless `GRPARSE_LAYOUT=off`; region labels)

`GRPARSE_LAYOUT_MODEL` selects which detector runs: `heron` (the default) or
`picodet`. Only the selected model's file has to be present; when it is absent
the server fails startup under `GRPARSE_LAYOUT=on` (the default), naming the
setting, the selection and the path it looked at. `GRPARSE_LAYOUT=off` is the
only way to run without layout; every document the CV path then reads carries
a typed `WARNING_CODE_LAYOUT_PASS_DISABLED` warning. `auto` is no longer
accepted.

- `layout_heron.onnx` — 17-label document layout detector, RT-DETR-v2
  architecture, published as ONNX at
  [docling-project/docling-layout-heron-onnx](https://huggingface.co/docling-project/docling-layout-heron-onnx)
  (manifest group `layout-heron`, fetched by default).

  sha256: `59c81a3a2923042d85034ffc487f8f47e4854117e879aef89b2b9f728fb4922a`
  (171,220,471 bytes)

  License: Apache-2.0. Label map, index = model class id: `0=caption,
  1=footnote, 2=formula, 3=list_item, 4=page_footer, 5=page_header,
  6=picture, 7=section_header, 8=table, 9=text, 10=title, 11=document_index,
  12=code, 13=checkbox_selected, 14=checkbox_unselected, 15=form,
  16=key_value_region`.

  Graph (opset 18): inputs `images [b,3,640,640]` **uint8** and
  `orig_target_sizes [b,2]` int64 **width first**; outputs `labels [b,300]`
  int64, `boxes [b,300,4]` float already in the original page's pixel space
  (xyxy), and `scores [b,300]` float.

  Preprocess: bilinear resize to 640x640 (no aspect preservation), RGB channel
  order, raw bytes — the graph rescales and normalizes internally, so there is
  no `1/255` and no mean/std here. Postprocess: no anchors and no NMS. A
  detection is dropped below the engine score gate `0.3`, then below its own
  label gate (`0.5` for caption, footnote, formula, list_item, page_footer,
  page_header, picture, table, text; `0.45` for section_header, title, code,
  checkbox_selected, checkbox_unselected, form, key_value_region,
  document_index); `title` is then emitted as `section_header`. Boxes clip to
  the page and the result sorts by confidence, then top, then left. Constants
  mirror the reference pipeline's layout postprocessor. Its wrapper-containment
  and R-tree overlap resolution are not ported, so co-located duplicates (a
  caption and a text over the same box, say) can both survive.

  On an Intel GPU the Intel image runs this model on its own Level Zero
  graph runtime, in float (README "Intel GPUs"). On the OpenVINO execution
  provider (the `NPU` and `CPU` devices) the session is pinned to single
  precision. The GPU plugin otherwise runs it at half precision, which costs
  real detections (on a measured page a section header at 0.815 and a title at
  0.511 disappear) and drifts boxes by up to 37 pixels; at single precision
  the GPU output matches CPU exactly. Random-input checks do not surface this,
  only real page renders do.

  This is the model the `layout-engine-test` heron golden was generated with.

- `layout_publaynet.onnx` — PicoDet layout detector from PaddleDetection's
  PP-StructureV2, trained on PubLayNet; ONNX export published by
  [RapidLayout](https://github.com/RapidAI/RapidLayout) (manifest group
  `layout-picodet`, fetched with `--layout picodet` or `--layout all`).

  sha256: `958aa6dcef1cc1a542d0a513b5976a3d5edbcc37d76460ec1e9f126358e4d100`

  License: Apache-2.0 (PaddleDetection model, RapidLayout packaging; PubLayNet
  dataset is CDLA-Permissive). Label map, index = model class id:
  `0=text, 1=title, 2=list, 3=table, 4=picture`. The reference names class 4
  "figure"; gRParse speaks one region vocabulary across both detectors, and it
  is the document schema's "picture".

  Preprocess: resize to 608x800 (no aspect preservation), scale 1/255,
  normalize mean `[0.485, 0.456, 0.406]` / std `[0.229, 0.224, 0.225]` applied
  in the image's loaded channel order, NCHW. Postprocess: PicoDet DFL decode
  (strides 8/16/32/64, 8 bins/side), per-class confidence 0.5, class-wise hard
  NMS at IoU 0.5. Constants mirror RapidLayout's `pp` handler, which is the
  reference `layout-engine-test` goldens were generated with.

  The selected model loads into a single session on the configured execution
  provider (CUDA, OpenVINO, or CPU) and every inference worker shares it;
  unlike the OCR sessions it is not pooled per worker, because the weights are
  large and `Ort::Session::Run` is thread-safe.

## Table structure (required unless `GRPARSE_TABLE_STRUCTURE=off`; cell spans and header rows)

With the pass off, table cells come from line geometry alone, and a document
that holds a table says so in a typed
`WARNING_CODE_TABLE_STRUCTURE_PASS_DISABLED` warning.

- `slanet_plus.onnx` — SLANet-plus table structure recognition from
  PaddleOCR's PP-StructureV3 line, ONNX export published by
  [RapidTable](https://github.com/RapidAI/RapidTable) on ModelScope
  (manifest group `table`, fetched by default).

  sha256: `d57a942af6a2f57d6a4a0372573c696a2379bf5857c45e2ac69993f3b334514b`

  License: Apache-2.0 (PaddleOCR model, RapidTable packaging). The token
  vocabulary (HTML structure tags plus colspan/rowspan attributes up to 20)
  is embedded in the model metadata under `character`.

  Preprocess: longest side to 488 preserving aspect (truncating), scale
  1/255, normalize mean `[0.485, 0.456, 0.406]` / std `[0.229, 0.224, 0.225]`
  in the image's loaded channel order, zero-pad to 488x488 top-left, NCHW.
  The export runs its decode loop in-graph and emits per-step token
  probabilities `[1, S, 50]` and cell corner boxes `[1, S, 8]`; postprocess is
  argmax to `eos`, cell boxes on `<td` tokens rescaled by the original crop
  size and the pad ratio. Constants mirror RapidTable's `PPTableStructurer`,
  the reference `table-structure-engine-test` goldens were generated with.

  Requires layout (that is what finds table regions); runs only on table
  crops, never full pages. When absent, tables fall back to the geometry
  word-to-cell grid.

- `slanet_plus_encoder.onnx`, `slanet_plus_step.onnx`, `slanet_plus.vocab`:
  the same network as two static graphs and its token vocabulary, derived
  from `slanet_plus.onnx` by `scripts/split_slanet.py` (manifest group
  `table`, url `split:slanet_plus.onnx`; never downloaded). The released
  model decodes in one ONNX `Loop` whose carried tensors grow each step,
  which native TensorRT cannot import, so the CUDA image runs the encoder
  once per crop (`x` f32 `[1,3,488,488]` to `features` `[1,256,96]`) and the
  decoder one step per token (`features`, `hidden` `[1,256]`, `previous`
  `[1,50]` one-hot to `next_hidden`, `structure` logits `[1,50]`, `location`
  `[1,8]`), driven by the server with the released loop's own rules (start
  at `sos`, feed back the argmax, stop at `eos` or 501 steps). The step is
  PaddleOCR's SLAHead rebuilt over the released weights; the script checks
  the split against the released model on ONNX Runtime CPU and fails the
  fetch when they differ (same token at every step, values within 1e-4;
  3.8e-6 measured). The CPU and OpenVINO images load
  `slanet_plus.onnx` itself and ignore these files.

## Figure classifier (required unless `GRPARSE_FIGURE_CLASSES=off`; picture class annotations)

With the pass off, pictures carry no class, and a document that holds a
picture says so in a typed
`WARNING_CODE_FIGURE_CLASSIFICATION_PASS_DISABLED` warning.

- `figure_classifier.onnx` — document figure classifier v2.5 (EfficientNet-B0,
  MIT license), published as ONNX at
  [docling-project/DocumentFigureClassifier-v2.5](https://huggingface.co/docling-project/DocumentFigureClassifier-v2.5).

  The published export needs one correction before it can be used, so the
  manifest carries two rows: `figure_classifier_upstream.onnx` (group
  `figure-upstream`, the download, sha256
  `27ffc48c27ae4e12c99b6f6de0dd730005245e47b70dd0c1339e62cbac3ec4c0`,
  16,940,439 bytes) and `figure_classifier.onnx` (group `figure`, URL
  `patch:figure_classifier_upstream.onnx`, sha256
  `8f24abc627f0451aae9a4320af887fba4b6c0a82af0142f4c32c7b40cba27fbc`,
  16,938,738 bytes). The fetch script downloads the first, runs
  `scripts/patch_figure_classifier.py` on it to write the second, and checks
  both hashes. Only `figure_classifier.onnx` has to stay on disk; the models
  image drops the upstream file after patching. By hand:

  ```bash
  uv run --with onnx --with onnxruntime --with numpy python \
    scripts/patch_figure_classifier.py \
    models/figure_classifier_upstream.onnx models/figure_classifier.onnx
  ```

  **What the patch corrects.** The export's final pooling node is an
  `AveragePool` whose `kernel_shape` is the channel count (`[1280, 1280]`)
  instead of its input's spatial extent (`[7, 7]`). ONNX Runtime's CPU
  provider clamps that and produces the right answer; the OpenVINO execution
  provider rejects the graph and the session never builds. An `AveragePool`
  over the whole spatial extent is exactly `GlobalAveragePool`, so the script
  swaps the node for one and touches nothing else. It then scores both graphs
  on the same input and refuses the result unless the maximum absolute
  difference is 0, which it is.

  26 classes, index = model output index: `0=logo, 1=photograph, 2=icon,
  3=engineering_drawing, 4=line_chart, 5=bar_chart, 6=other, 7=table,
  8=flow_chart, 9=screenshot_from_computer, 10=signature,
  11=screenshot_from_manual, 12=geographical_map, 13=pie_chart,
  14=page_thumbnail, 15=stamp, 16=music, 17=calendar, 18=qr_code, 19=bar_code,
  20=full_page_image, 21=scatter_plot, 22=chemistry_structure,
  23=topographical_map, 24=crossword_puzzle, 25=box_plot`.

  **This file replaced a 16-class predecessor of the same name.** The class
  count is read from the graph at startup, so a stale file stops the server
  with both counts rather than failing on the first figure of the first
  document; `scripts/fetch-models.sh --verify` names a stale file too.

  Preprocess (opset 20, unchanged from the predecessor): RGB order (unlike the
  OCR-family models), resize 224x224, scale 1/255, normalize mean
  `[0.485, 0.456, 0.406]` / std `[0.47853944, 0.4732864, 0.47434163]`, NCHW.
  Output is raw logits; gRParse softmaxes and attaches every class sorted by
  confidence as a `classification` annotation on the PictureItem.

  Requires layout; runs only on picture crops. When absent, pictures keep
  their bounding boxes and simply carry no class annotation.

## Chunk tokenizer (optional; counts tokens as an embedding model does)

- `chunk/tokenizer.json` — a HuggingFace tokenizer.json for the hybrid
  chunker's `hf/1` tokenizer option, so `max_tokens` and `num_tokens` are
  measured in the embedding model's own units. The file in the manifest (group
  `tokenizer`, fetched with `--tokenizer`) is all-MiniLM-L6-v2's, Apache-2.0,
  sha256 `be50c3628f2bf5bb5e3a7f17b1f74611b2561a3a27eeab05e5aa30f411572037`;
  any other model's tokenizer.json works in its place, the file is not
  checked at startup.

  The resolution order is the request's `tokenizer_path`, then
  `$GRPARSE_CHUNK_TOKENIZER`, then this file. The file's own `padding` and
  `truncation` settings are stripped on load: some published tokenizer.json
  files ship fixed-length padding, which would count pads instead of text.
  A request that asks for `hf/1` without a resolvable file fails with
  `INVALID_ARGUMENT`; everything chunks under the built-in `wordish/1`
  counter when the file is absent and `hf/1` is never requested.

- `chunk/sentence_bert_config.json` states how many tokens that model takes
  (`max_seq_length`, 256). A request that leaves `max_tokens` out gets this
  limit less the model's special tokens. The file, or a `tokenizer_config.json`
  with a `model_max_length`, belongs beside any tokenizer.json put here; without
  one a request has to state `max_tokens`.

- `sentence-transformers--all-MiniLM-L6-v2/` holds the same two files once more,
  for requests that name the model: `tokenizer` may be
  `sentence-transformers/all-MiniLM-L6-v2`. Any other model is read the same way
  from `<organization>--<model>/` or, for a name without an organization, from
  `<model>/`, which holds its `tokenizer.json` and one of the two files that
  state its limit. With a `tokenizer_config.json` put the model's `config.json`
  there too: some tokenizers read more than their model has positions for, and
  the smaller number counts. `$GRPARSE_TOKENIZER_DIR` puts these folders
  somewhere else than the models directory. A model with the name of a folder
  that is here already, such as `chunk`, needs that: in the models directory the
  name `chunk` reads the file that is there for `hf/1`.
