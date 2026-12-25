# The stack on an 8 GB Jetson Orin Nano

One Compose file runs every parser of the stack on an Orin Nano with
JetPack 7. The GPU and all processes of the board share 7.3 GB, so this page
says what runs there, how much memory each part takes, and what to run on a
PC. The numbers were measured on such a board, which had no swap, with the
images published on 2026-12-24. Older ones keep more memory. If you have
`latest` images from before that day, fetch the current ones:
`docker compose -f compose.jetson.yaml pull`.

## Start it

Every release attaches `compose.jetson.yaml`. In a checkout,
`scripts/single-compose.py jetson > compose.jetson.yaml` renders the same file.
It needs Compose 2.30 or newer and Docker with access to the GPU. Docker 29.9
with version 1.19 of the NVIDIA container toolkit has that without any setup. If
yours says that it cannot use the GPU, make `nvidia` its default runtime:
`sudo nvidia-ctk runtime configure --runtime=docker --set-as-default`, then
restart Docker.

```sh
docker compose -f compose.jetson.yaml up -d
docker compose -f compose.jetson.yaml logs -f grparse   # until "gRParse listening"
docker compose -f compose.jetson.yaml restart grparse   # once, after the first start
```

The first start takes about 20 minutes, because gRParse builds its GPU engines
on the board. It keeps them in a volume, so later starts take under a minute.
After that build gRParse holds 2 GB more than it needs, and the one restart
gives it back.

The web page is on port 8080. It has no login and anyone on your network can
open it, so use the board on a network you trust. gRPC is on 127.0.0.1:50051,
for programs on the board only.

Have 5.5 GB free before the first start (`free -m`, column "available"). A
desktop, a browser or another model server takes from the same memory.

## Runs on the board

The whole stack takes about 2 GB when it has just started: gRParse 1.2 GB,
speech 0.3 GB, the web pages 0.3 GB, the two Java services 0.15 GB, and all
other parsers together 0.1 GB.

| Feature | Services that do it | Their memory at work |
| --- | --- | --- |
| PDFs and scans: text, OCR, layout, tables, picture classes | grparse on the GPU | 2 to 2.3 GB with 4 files at once |
| The PDF file itself | pdfium, pdf-inspector | 0.3 GB and 0.15 GB for most files, up to 1.2 GB and 0.25 GB for four papers with dense drawings at once |
| Images (PNG, JPEG, TIFF) | grparse on the GPU | as for PDFs |
| Word and PowerPoint | libreoffice | 0.6 to 1 GB; 1.7 GB for 130 slides with 1,500 pictures |
| Excel and ODS | libreoffice, and calamine beside it | 0.6 to 1 GB and 0.15 GB; a workbook of 35 million characters takes up to 1.5 GB more in grparse |
| CSV | libreoffice | as for Excel |
| Email with attachments | email | 0.1 GB; 0.4 GB for messages of 57 MB |
| HTML, Markdown, AsciiDoc, LaTeX, JSON | markup | 0.05 GB |
| Picking parts of an HTML page by CSS selector | lol-html | 0.05 GB |
| EPUB | epub, and markup for its chapters | 0.05 GB |
| XML, mainframe files, web archives | xml, ebcdic, fastwarc | 0.02 GB, 0.1 GB, and less than 0.01 GB |
| Speech and video to text (whisper base) | asr on the CPU | 0.45 GB |
| The web page and the page of each parser | proxy, shell, the `-ui` services | 0.02 to 0.06 GB each. While a file is converted, the Document page takes about ten times its size, far more when it holds very large tables, and the LibreOffice page six times |

Give the Document page one file of up to about 40 MB at a time; a scan of 41 MB
took 80 seconds. Give it much less when the file holds very large tables: a
workbook of 6 MB with 600,000 cells is too much for its limit of 1 GB (tried on
a PC, with a stand-in for gRParse). With a scan of 98 MB the page itself needs
1 GB. That worked once; in the next run the page was stopped at its limit, and
a higher limit did not help. Send all of these over gRPC, where the same scan
took 2 minutes.

The page converts every file twice, once to show the progress. A deck of 130
slides took 3 minutes there and left 0.2 GB of memory. An office file that takes
much longer can run into the limit of 5 minutes, so send it over gRPC, where it
is converted once.

The LibreOffice, FastWARC and ASR pages take larger files. The LibreOffice page
converted a Word file with 111 MB of pictures; at six times the file, its limit
of 1 GB ends at about 150 MB. The PDF, EPUB, markup, XML, email, mainframe and
LOL HTML pages stop at files of more than a few MB, with a message that no bytes
arrived. This is so on every machine. Use the Document page for larger PDF,
EPUB, markup, XML and email files, and gRPC for larger mainframe files and for
picking parts of a page.

## Run it on a PC

| Feature | Why not on the board | What the PC needs |
| --- | --- | --- |
| Descriptions of pictures | They need a vision model. The 7B model of the stack stops with "out of memory" while it loads, even with nothing else running | 6.5 GB of free GPU memory |
| Formulas as LaTeX | The same model | the same server |
| Whole pages read by a vision model (the `vlm` pipeline) | The file starts no server for it. A small page model of 258 million parameters did run on the board and took 1.1 GB; the 7B model does not fit | what its model needs; see [VLM and enrichment servers](COMPOSE-PORTABILITY.md#vlm-server) |
| Another PDF reader in place of pdfium (`GRPARSE_PDF_BACKEND=qparse:50070`) | It converts PDFs here, but keeps 0.6 GB after a few of them, and pages then wait up to 5 minutes for memory | nothing special |

Without a server, a request for descriptions or formulas still returns the rest
of the document, as a partial success with an error that names the missing
server. A request for the `vlm` pipeline fails.

Ask for descriptions in the gRPC request, with `do_picture_description` and
`include_images`: they need the pictures in the same answer. The document page
has no switch for them. The Enrich page describes one image at a time.

### Start the model server on the PC

With `compose.nvidia.yaml` of the same release on a PC with an NVIDIA GPU:

```sh
export LLAMA_API_KEY=<a key you make up>
docker compose -f compose.nvidia.yaml run -d --name vlm -p 8081:8080 -e LLAMA_API_KEY vlm-server-nvidia
docker update --restart unless-stopped vlm   # so that it comes back after a reboot
```

The first start downloads 5.5 GB. With an Intel Arc GPU, use
`compose.intel.yaml` and `vlm-server-intel`. The server listens on every
address of the PC, and the key and the pictures cross the network in clear
text. Put the PC's own address before the port (`-p <address>:8081:8080`) when
it is on more than one network.

On the board, write the address and the key into a file named `.env` next to
`compose.jetson.yaml`, so that every later `up` finds them:

```sh
ENRICH_VLM_URL=http://<address of the PC>:8081
ENRICH_VLM_API_KEY=<the same key>
```

Then run `docker compose -f compose.jetson.yaml up -d` again.

A page converted by a vision model goes to another server. `VLM_ENDPOINT` and
`VLM_API_KEY` in the same file name that one.

## When memory runs out

- Every service has a limit. The two Java services answer a request that needs
  more with an error. In the others the kernel stops the process that wants
  more, every request it was working on fails, and Docker or the service itself
  starts it again.
- The limits add up to more than the board has. When the board itself runs
  short, the kernel is told to look at LibreOffice first and at gRParse next. It
  also counts how much each process holds, so a large program outside this file
  can still be the one it stops.
- gRParse starts a page only when 768 MB are free for it, and otherwise waits
  up to 5 minutes for them. When PDFs suddenly take minutes, that is why.
- The heaviest files tried one after the other over gRPC: workbooks of 35
  million characters, a deck of 130 slides, and a scan of 98 MB, with at least
  0.3 GB left.
- To leave something out, stop it:
  `docker compose -f compose.jetson.yaml stop asr email enrich` gives about
  0.45 GB back. Files that need a stopped service then fail.
- To see what is in use: `docker stats --no-stream` and `free -m`. `docker
  stats` shows GPU memory only in part. The GPU driver also keeps up to 0.9 GB
  of freed GPU memory for itself, which `free` shows as used and the next page
  takes again.
