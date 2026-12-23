# The stack on an 8 GB Jetson Orin Nano

One Compose file runs every parser of the stack on an Orin Nano with
JetPack 7. The GPU and all processes of the board share 7.3 GB, so this page
says what runs there, how much memory each part takes, and what to run on a
PC. Every number was measured on the board with this file.

## Start it

Every release attaches `compose.jetson.yaml`. In a checkout,
`scripts/single-compose.py jetson > compose.jetson.yaml` renders the same file.

```sh
docker compose -f compose.jetson.yaml up -d
docker compose -f compose.jetson.yaml logs -f grparse   # until "gRParse listening"
docker compose -f compose.jetson.yaml restart grparse   # once, after the first start
```

The first start takes about 20 minutes, because gRParse builds its GPU engines
on the board. It keeps them in a volume, so later starts take under a minute.
After that build gRParse holds 2 GB more than it needs, and the one restart
gives it back.

The web page is on port 8080 and gRPC on 127.0.0.1:50051.

Have 5.5 GB free before the first start (`free -m`, column "available"). A
desktop, a browser or another model server takes from the same memory.

## Runs on the board

The whole stack takes about 2.5 GB when nothing is converted: gRParse 1.2 GB,
speech 0.4 GB, the two Java services 0.2 GB, the web pages 0.3 GB, and all
other parsers together 0.1 GB.

| Feature | Service that does it | Its memory at work |
| --- | --- | --- |
| PDFs and scans: text, OCR, layout, tables, picture classes | grparse on the GPU | 2 GB with 4 files at once |
| The PDF file itself | pdfium, pdf-inspector | 0.25 GB and 0.15 GB for most files, up to 1.2 GB and 0.4 GB for four papers with dense drawings at once |
| Images (PNG, JPEG, TIFF) | grparse on the GPU | as for PDFs |
| Word and PowerPoint | libreoffice | 0.6 to 1 GB; 1.7 GB for 130 slides with 1,500 pictures |
| Excel, ODS, CSV | calamine | 0.15 GB, and up to 1.5 GB more in grparse for a workbook of 35 million characters |
| Email with attachments | email | 0.1 GB |
| HTML, Markdown, AsciiDoc, LaTeX, JSON | lol-html, markup | 0.05 GB |
| EPUB, XML, mainframe files, web archives | epub, xml, ebcdic, fastwarc | 0.06 GB or less each |
| Speech and video to text (whisper base) | asr on the CPU | 0.45 GB |
| The web page and the page of each parser | proxy, shell, the `-ui` services | 0.02 to 0.06 GB each |

## Run it on a PC

| Feature | Why not on the board | What the PC needs |
| --- | --- | --- |
| Descriptions of pictures | They need a vision model. The 7B model of the stack stops with "out of memory" while it loads, even with nothing else running | 6.5 GB of free GPU memory |
| Formulas as LaTeX | The same model | the same server |
| Whole pages read by a vision model (the `vlm` pipeline) | The file starts no server for it. A small page model of 258 million parameters did run on the board and took 1.1 GB; the 7B model does not fit | what its model needs; see [VLM and enrichment servers](COMPOSE-PORTABILITY.md#vlm-server) |

Without a server, a request for descriptions or formulas still returns the rest
of the document, as a partial success with an error that names the missing
server. A request for the `vlm` pipeline fails.

Descriptions need the pictures in the same answer: ask for both, on the web
page or with `include_images` and `do_picture_description`.

### Start the model server on the PC

With `compose.nvidia.yaml` of the same release on a PC with an NVIDIA GPU:

```sh
export LLAMA_API_KEY=<a key you make up>
docker compose -f compose.nvidia.yaml run -d --name vlm -p 8081:8080 -e LLAMA_API_KEY vlm-server-nvidia
```

The first start downloads 5.5 GB. With an Intel Arc GPU, use
`compose.intel.yaml` and `vlm-server-intel`. Then on the board:

```sh
export ENRICH_VLM_URL=http://<address of the PC>:8081 ENRICH_VLM_API_KEY=<the same key>
docker compose -f compose.jetson.yaml up -d
```

A page converted by a vision model goes to another server, which
`VLM_ENDPOINT` names in the same way.

## When memory runs out

- Every service has a limit. One that wants more is stopped inside its own
  container, the request that asked for it fails, and Docker starts it again.
- The limits add up to more than the board has. When the board itself runs
  short, the kernel stops LibreOffice first and gRParse next.
- gRParse starts a page only when 768 MB are free for it, and otherwise waits
  up to 5 minutes for them. When PDFs suddenly take minutes, that is why.
- The heaviest files tried one after the other: workbooks of 35 million
  characters, then a deck of 130 slides, with at least 0.5 GB left.
- To leave something out, name the services you want:
  `docker compose -f compose.jetson.yaml up -d grparse pdfium pdf-inspector`.
  Without speech and the Java services the stack takes 0.6 GB less.
- To see what is in use: `docker stats --no-stream` and `free -m`. `docker
  stats` shows GPU memory only in part. The GPU driver also keeps up to 0.9 GB
  of freed GPU memory for itself, which `free` shows as used and the next page
  takes again.
