# Test-only: lets one binary run the case alone, or with a real copy.
import sys
def sub(path, old, new):
    s = open(path).read()
    assert s.count(old) == 1, (path, s.count(old))
    open(path, "w").write("#include <cstdlib>\n" + s.replace(old, new))
move = "    *collector_document->mutable_document() = std::move(outcome.document);"
sub("src/streaming/document_stream_legs.cpp", move,
    '    if (std::getenv("REAL_COPY")) *collector_document->mutable_document() = outcome.document; else\n' + move)
sub("tests/streaming_service_test.cpp", "int main() {\n",
    'int main() {\n  if (std::getenv("CASE_ALONE")) {\n    return grparse_test::run_test_main("case-alone", {[] { verify_collector_document_moves_into_its_event(); }});\n  }\n')
