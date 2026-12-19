# Collector strategy

gRParse is gRPC-first: it does not grow a parser for every format it accepts.
Each format family is owned by a standalone gRPC service that already does
that format well — fastwarc for WARC archives, LibreOfficeKit for office
documents, whisper.cpp for audio, quick-xml for XML, calamine-style row
readers for EBCDIC records, and so on. Every one of those services speaks
its own typed, streaming protobuf contract and ships on its own schedule.
gRParse itself is one more service in that fleet: its in-process contribution
is the CV path (ONNX Runtime OCR and layout over raster images and PDF pages).
PDF pages themselves come over the wire from a PDF backend service
(`GRPARSE_PDF_BACKEND`, grpc-pdfium by default in the stack; see
`docs/pdf-backend-services.md`). The rule is that a parser lives in exactly
one place, and everything else reaches it over the wire.

The coordinator's side of that deal is small and uniform. gRParse vendors
each collector's `.proto` files byte-identical into `collectors/` and never
edits them — the owning repo keeps its wire contract. A collector is
configured with one environment variable (`GRPARSE_<NAME>_TARGET=host:port`);
an unconfigured collector is simply unavailable, not an error. When a parse
request arrives, the caller either names the collectors explicitly or leaves
the selection empty, in which case gRParse routes by filename and content
type: office formats to libreoffice, WARC to fastwarc, audio/video to asr,
`.eml`/`.msg` to email, XML and its archive forms to xml, `.epub` to epub,
text markup to markup, the wiki storage dialect to the in-process handler
below, and PDF/raster to the in-process CV path — with one
twist: a PDF routes to the pdf inspector instead when one is configured,
and its classification then decides between the collector's own fast-path
Document (text-based) and a CV run whose OCR is restricted to the pages
the inspector named. Workbook plans fan out: a routed workbook upload
(never CSV) keeps libreoffice as its default and gains a calamine leg
whenever that endpoint is configured, so the merge sees two readings of the
same file and the claim ranks decide conflicts: the primary's body is the
document's body, and a fan-out leg whose primary lived merges only its
document-level account, its own body reading dropped (`retain_claims_only`)
except for calamine's cells, which replace the cells of the sheet tables
libreoffice placed (`adopt_calamine_cells`, `src/workbook_cells.cpp`),
while a fan-out leg whose primary failed keeps its full reading as the only
body. Word processing and presentation uploads have libreoffice alone, so a
libreoffice failure on them fails the parse with that leg's status. Three
collectors require explicit selection. EBCDIC needs a caller-supplied
layout. lol-html extracts targeted CSS selectors. Unlimited OCR reads
whole documents on a separately configured model service.

Unlimited OCR receives rendered pages once the upload is complete. The
coordinator sends one PNG at a time while reading the decode stream. It
checks the ordered page records and their step counts against the trailer
before merging the folded Document and its generation traces.

For byte-stream collectors, gRParse streams the source bytes
to the service as the request arrives, and each collector
streams typed events back as it parses — records, chapters, rows, envelope
parts. Two fold shapes exist. Most collectors can project their own event
stream into a `Document` server-side (their `emit_document` option), so
gRParse asks for that event and drains the rest: the fold happens where the
events were made, and attribution stays with the collector. Four contracts
have no document event by design: libreoffice's page events, lol-html's
selector matches, fastwarc's record stream, and calamine's handle-based
cell streams. For those, gRParse folds client-side into the same
`Document` shape. Either way, every collector's
contribution arrives as one `ai.pipestream.document.v1.Document` whose items
carry a `CollectorSource` tag.

The coordinator runs the selected collectors concurrently and merges their
documents additively in plan order: item references renumber, sources never
overwrite each other, and the merged result is deterministic regardless of
finish order. Choosing a winner among sources is deliberately left to
downstream consumers. Failure degrades instead of sinking the parse: a
collector that errors becomes a failure entry naming the collector and its
gRPC status, and the parse fails only when every selected collector fails.
On the streaming RPC, each collector's document is emitted as a
`CollectorDocument` event the moment that collector finishes, interleaved
with the CV path's page events, so a client watching the stream sees
multi-format results assemble in real time.

The rule has one deliberate exception besides the CV path. The wiki storage
dialect is XHTML with a macro layer in the `ac:` and `ri:` namespaces, and
no service in the fleet owns it: routed as generic markup its macros are
mangled or dropped, and standing up a service for one XML subset with a
fixed construct set would buy a network hop and a deployment rather than a
parser. It is therefore handled in process, by a dependency free parse over
that subset (`COLLECTOR_CONFLUENCE`). It is a collector like any other from
every other angle: it stamps its own `CollectorSource`, it merges
additively, it degrades into a failure entry, and it can be selected
explicitly beside remote collectors. The bar for the next such exception is
the same one it cleared: a constrained format with no owner anywhere else.

The mechanics — the routing table, per-collector env vars, fold details, and
the merge contract — are in the README's collector scatter-gather section;
the vendored contracts are documented in `collectors/README.md`. This
document is only about why it is built this way: one coordinator, many
independent best-of-breed parsers, joined by streams rather than by code.
