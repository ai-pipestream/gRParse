# The protobuf contracts every build shares: staged under their import paths,
# compiled by protoc, and built into grparse_proto. google.rpc.Status, from
# gRPC's own tree, has a protoc step of its own; so does each optional leg's
# contract, in the leg's file.

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(STAGED_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/proto")
file(MAKE_DIRECTORY "${GENERATED_DIR}")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/document/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/office/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/email/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/lolhtml/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/fastwarc/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/calamine/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1")
file(MAKE_DIRECTORY "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1")
configure_file(document.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/document/v1/document.proto" COPYONLY)
configure_file(parse_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_types.proto" COPYONLY)
configure_file(parse.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse.proto" COPYONLY)
configure_file(parse_stream.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_stream.proto" COPYONLY)
configure_file(office_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/office/v1/office_service.proto" COPYONLY)
# The collector wire contracts, vendored byte-identical from their repos
# (collectors/README.md). epub_types.proto stages under its import path name.
configure_file(collectors/asr_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1/asr_service.proto" COPYONLY)
configure_file(collectors/email_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/email/v1/email_service.proto" COPYONLY)
configure_file(collectors/xml.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml.proto" COPYONLY)
configure_file(collectors/xml_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml_service.proto" COPYONLY)
configure_file(collectors/unlimited_ocr.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.proto" COPYONLY)
configure_file(collectors/ebcdic.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic.proto" COPYONLY)
configure_file(collectors/ebcdic_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.proto" COPYONLY)
configure_file(collectors/epub_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/types.proto" COPYONLY)
configure_file(collectors/epub_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/epub_service.proto" COPYONLY)
configure_file(collectors/markup.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup.proto" COPYONLY)
configure_file(collectors/markup_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup_service.proto" COPYONLY)
configure_file(collectors/lolhtml_types.proto
  "${STAGED_PROTO_DIR}/lolhtml/v1/types.proto" COPYONLY)
configure_file(collectors/lolhtml_service.proto
  "${STAGED_PROTO_DIR}/lolhtml/v1/lolhtml_service.proto" COPYONLY)
configure_file(collectors/warc.proto
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc.proto" COPYONLY)
configure_file(collectors/warc_service.proto
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc_service.proto" COPYONLY)
# pdf_types.proto stages under its import path name, like epub_types.proto.
configure_file(collectors/pdf_types.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/types.proto" COPYONLY)
configure_file(collectors/pdf_service.proto
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/pdf_service.proto" COPYONLY)
# calamine_types.proto stages under its import path name, like
# epub_types.proto; the calamine package is calamine.v1, not ai.pipestream.*.
configure_file(collectors/calamine_types.proto
  "${STAGED_PROTO_DIR}/calamine/v1/types.proto" COPYONLY)
configure_file(collectors/calamine_service.proto
  "${STAGED_PROTO_DIR}/calamine/v1/calamine_service.proto" COPYONLY)
# The PdfBackendService contract (backends/README.md; canonical home is the
# parser-protos repo), staged under the package import path.
configure_file(backends/pdf_backend_types.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.proto" COPYONLY)
configure_file(backends/pdf_backend_service.proto
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.proto" COPYONLY)
# The OpenNLP analysis document Document.analyses carries verbatim, vendored
# from the opennlp-sandbox gRPC API (collectors/README.md).
configure_file(collectors/opennlp_document.proto
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.proto" COPYONLY)
configure_file(collectors/opennlp_annotations.proto
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.proto" COPYONLY)

set(DOCUMENT_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/document/v1/document.proto")
set(PARSE_TYPES_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_types.proto")
set(PARSE_SERVICE_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse.proto")
set(PARSE_STREAM_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/parse/v1/parse_stream.proto")
set(OFFICE_PROTO "${STAGED_PROTO_DIR}/ai/pipestream/office/v1/office_service.proto")
set(COLLECTOR_PROTOS
  "${STAGED_PROTO_DIR}/ai/pipestream/asr/v1/asr_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/email/v1/email_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/xml/v1/xml_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/types.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/epub/v1/epub_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/markup/v1/markup_service.proto"
  "${STAGED_PROTO_DIR}/lolhtml/v1/types.proto"
  "${STAGED_PROTO_DIR}/lolhtml/v1/lolhtml_service.proto"
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc.proto"
  "${STAGED_PROTO_DIR}/fastwarc/v1/warc_service.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/types.proto"
  "${STAGED_PROTO_DIR}/ai/pipestream/pdf/v1/pdf_service.proto"
  "${STAGED_PROTO_DIR}/calamine/v1/types.proto"
  "${STAGED_PROTO_DIR}/calamine/v1/calamine_service.proto"
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.proto"
  "${STAGED_PROTO_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.proto"
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.proto"
  "${STAGED_PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.proto")
set(COLLECTOR_GENERATED
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.h"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.h"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.h"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.h"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
  "${GENERATED_DIR}/calamine/v1/types.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.pb.h"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.h"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.h"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.h")
add_custom_command(
  OUTPUT "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.h"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.h"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.h"
         ${COLLECTOR_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${DOCUMENT_PROTO} ${PARSE_TYPES_PROTO} ${PARSE_SERVICE_PROTO} ${PARSE_STREAM_PROTO}
       ${OFFICE_PROTO} ${COLLECTOR_PROTOS}
  DEPENDS document.proto parse_types.proto parse.proto parse_stream.proto office_service.proto
          collectors/asr_service.proto collectors/email_service.proto
          collectors/xml.proto collectors/xml_service.proto
          collectors/unlimited_ocr.proto
          collectors/ebcdic.proto collectors/ebcdic_service.proto
          collectors/epub_types.proto collectors/epub_service.proto
          collectors/markup.proto collectors/markup_service.proto
          collectors/lolhtml_types.proto collectors/lolhtml_service.proto
          collectors/warc.proto collectors/warc_service.proto
          collectors/pdf_types.proto collectors/pdf_service.proto
          collectors/calamine_types.proto collectors/calamine_service.proto
          backends/pdf_backend_types.proto backends/pdf_backend_service.proto
          collectors/opennlp_document.proto collectors/opennlp_annotations.proto
          protoc grpc_cpp_plugin
  VERBATIM)
# STATIC explicitly, same reason as grparse_core in CMakeLists.txt.
# google.rpc.Status, the gRPC rich-error envelope. A rejection carries its
# typed detail (OptionRejection) packed in Status.details, the encoding every
# gRPC client library decodes; the schema comes from grpc's own googleapis.
set(RPC_STATUS_PROTO_ROOT "${grpc_SOURCE_DIR}/third_party/googleapis")
add_custom_command(
  OUTPUT "${GENERATED_DIR}/google/rpc/status.pb.cc"
         "${GENERATED_DIR}/google/rpc/status.pb.h"
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${RPC_STATUS_PROTO_ROOT}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       ${RPC_STATUS_PROTO_ROOT}/google/rpc/status.proto
  DEPENDS ${RPC_STATUS_PROTO_ROOT}/google/rpc/status.proto protoc
  VERBATIM)
add_library(grparse_proto STATIC
  "${GENERATED_DIR}/google/rpc/status.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/parse/v1/parse_stream.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/asr/v1/asr_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/email/v1/email_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/xml/v1/xml_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/epub/v1/epub_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/markup/v1/markup_service.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.pb.cc"
  "${GENERATED_DIR}/lolhtml/v1/lolhtml_service.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc.grpc.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.pb.cc"
  "${GENERATED_DIR}/fastwarc/v1/warc_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/pdf/v1/pdf_service.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.pb.cc"
  "${GENERATED_DIR}/calamine/v1/types.grpc.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.pb.cc"
  "${GENERATED_DIR}/calamine/v1/calamine_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_types.grpc.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.cc"
  "${GENERATED_DIR}/ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.grpc.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.grpc.pb.cc")
target_include_directories(grparse_proto PUBLIC "${GENERATED_DIR}")
target_link_libraries(grparse_proto PUBLIC grpc++)
# Generated messages add PROTOBUF_TSAN_DECLARE_MEMBER only in TUs compiled
# with ThreadSanitizer. Leaving this library unsanitized while first-party
# code is instrumented makes every inline accessor see a different Impl_
# layout, which corrupts string fields under TSan.
if(GRPARSE_SANITIZE)
  target_compile_options(grparse_proto PRIVATE
    -fsanitize=${GRPARSE_SANITIZE} -fno-omit-frame-pointer -g)
endif()
