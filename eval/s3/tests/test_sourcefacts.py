from s3.sourcefacts import source_facts
from s3.tests.fixtures import epub_bytes, zip_bytes


def test_html_headings_and_title() -> None:
    page = b"<html><head><title> My &amp; Page </title><script>var h='<h4>'</script></head><body><h1>A <em>b</em></h1><H2 id=x>B</H2><!-- <h3>c</h3> --></body></html>"
    facts = source_facts("html", "html", page)
    assert facts.headings == [(1, "A b"), (2, "B")] and facts.title == "My & Page" and facts.has_text
    bare = source_facts("html", "html", b"<html><head><title>T</title></head><body><div class=a></div></body></html>")
    assert bare.has_text is False and bare.title == "T"


def test_the_title_of_a_drawing_is_not_the_title_of_the_page() -> None:
    drawing = b"<svg><title>Menu icon</title><path/></svg>"
    facts = source_facts("html", "html", b"<h1>Welcome</h1>" + drawing + b"<h2>More</h2>")
    assert (facts.title, facts.headings) == (None, [(1, "Welcome"), (2, "More")])
    named = source_facts("html", "html", drawing + b"<title>Page</title>" + drawing)
    assert named.title == "Page"
    # a slide drawn around its text, and a drawing nobody closed
    slide = b"<svg><foreignObject><h1>Intro</h1></foreignObject></svg><svg><path><h2>Plan</h2>"
    assert source_facts("html", "html", slide).headings == [(1, "Intro"), (2, "Plan")]


def test_the_title_behind_a_broken_drawing_is_the_title_of_the_page() -> None:
    for before in (
        "<template><svg><path></template>",
        "<noscript><svg><path></noscript>",
        "<svg><template><svg></template></svg>",
        "<svg><template></svg></template><title>Draw</title></svg>",
        "<svg><path><p>text</p>",
        "<div><svg><path></div>",
        "<svg><svg><path></svg><p>text</p>",
        "<svg><foreignObject><svg></foreignObject></svg>",
        "<svg><foreignObject>",
    ):
        facts = source_facts("html", "html", f"{before}<title>Page</title><h1>Hi</h1>".encode())
        assert (facts.title, facts.headings) == ("Page", [(1, "Hi")]), before
    for drawing in ("<svg><g><title>Draw</title></g></svg>", "<svg><svg></svg><title>Draw</title></svg>",
                    "<svg><foreignObject><p>a</p></foreignObject><title>Draw</title></svg>"):
        assert source_facts("html", "html", f"{drawing}<h1>Hi</h1>".encode()).title is None, drawing


def test_html_headings_ignore_tags_quoted_in_attributes_and_templates() -> None:
    page = (b"<html><body><h2>Real</h2>"
            b'<p><a title="The <h1> to <h6> elements are headings. <h6> is the lowest.">x</a></p>'
            b"<template><h3>Not rendered</h3></template><textarea><h4>typed</h4></textarea>"
            b"<pre>&lt;h5&gt;escaped&lt;/h5&gt;</pre><h6>Last</h6></body></html>")
    facts = source_facts("html", "html", page)
    assert facts.headings == [(2, "Real"), (6, "Last")]


def test_markdown_headings_skip_fences_and_read_setext() -> None:
    text = b"---\ntitle: Front Matter\n---\nTitle\n=====\n\n# One *bold* #\n\n```\n# not a heading\n```\n\n## [Two](x)\n\nSub\n---\n"
    facts = source_facts("md", "markdown", text)
    assert facts.headings == [(1, "Title"), (1, "One bold"), (2, "Two"), (2, "Sub")] and facts.title == "Front Matter"


def test_email_attachments() -> None:
    mail = (b"From: a@b\r\nContent-Type: multipart/mixed; boundary=x\r\n\r\n--x\r\n"
            b"Content-Disposition: attachment; filename=a.pdf\r\n\r\n--x\r\nContent-Disposition: inline\r\n\r\n--x--")
    facts = source_facts("eml", "email", mail)
    assert facts.attachments == 1 and facts.multipart


def test_epub_spine_from_opf() -> None:
    facts = source_facts("epub", "epub", epub_bytes())
    assert facts.spine == [("OEBPS/text/chap1.xhtml", "application/xhtml+xml"),
                           ("OEBPS/text/chap2.xhtml", "application/xhtml+xml")]
    assert facts.extra["empty_spine"] == ["OEBPS/text/chap2.xhtml"], "a page-number anchor alone shows nothing"
    assert not source_facts("epub", "epub", b"not a zip").ok


def test_office_zip_facts() -> None:
    deck = zip_bytes({"ppt/slides/slide1.xml": b"<p/>", "ppt/slides/slide2.xml": b"<p/>", "ppt/slides/_rels/slide1.xml.rels": b""})
    assert source_facts("pptx", "deck", deck).slides == 2
    word = zip_bytes({"word/document.xml": b"<w:body><w:drawing><pic:pic/></w:drawing><pic:pic/></w:body>"})
    assert source_facts("docx", "word", word).inline_pictures == 2
    boxed = zip_bytes({"word/document.xml": b"<w:body><mc:AlternateContent><mc:Choice><pic:pic/></mc:Choice>"
                                            b"<mc:Fallback><v:textbox><pic:pic/></v:textbox></mc:Fallback>"
                                            b"</mc:AlternateContent></w:body>"})
    assert source_facts("docx", "word", boxed).inline_pictures == 1
    workbook = (b'<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" '
                b'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">'
                b'<sheets><sheet name="Data" sheetId="1" r:id="rId1"/><sheet name="Blank" sheetId="2" r:id="rId2"/></sheets></workbook>')
    rels = (b'<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            b'<Relationship Id="rId1" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Target="worksheets/sheet2.xml"/></Relationships>')
    book = zip_bytes({"xl/workbook.xml": workbook, "xl/_rels/workbook.xml.rels": rels,
                      "xl/worksheets/sheet1.xml": b'<sheetData><row><c r="A1"><v>1</v></c></row></sheetData>',
                      "xl/worksheets/sheet2.xml": b"<sheetData/>"})
    assert source_facts("xlsx", "sheet", book).sheets == [("Data", True), ("Blank", False)]


def test_csv_grid() -> None:
    # Blank records inside the data keep their sheet row.
    facts = source_facts("csv", "sheet", b"\xef\xbb\xbfa,b,c\n1,2,3\n\n,,\n4,5\n")
    assert (facts.csv_rows, facts.csv_cols) == (5, 3)


def test_csv_grid_ignores_padding_columns_and_trailing_blank_records() -> None:
    # The napierone export shape: every record padded with empty fields and
    # the file closed by comma-only records.
    data = b"Family,Entity,Amount,,\r\nHMRC,VOA,599.00,,\r\n,,,,\r\n,,,,\r\n"
    facts = source_facts("csv", "sheet", data)
    assert (facts.csv_rows, facts.csv_cols) == (2, 3)


def test_csv_grid_is_anchored_at_a1() -> None:
    # Leading blank records and columns still count, as the sheet keeps them.
    facts = source_facts("csv", "sheet", b",,,\n,,,\n,b,,\n,2,,\n")
    assert (facts.csv_rows, facts.csv_cols) == (4, 2)


def test_csv_grid_counts_a_quoted_newline_once() -> None:
    facts = source_facts("csv", "sheet", b'a,b\n"two\nlines",2\n')
    assert (facts.csv_rows, facts.csv_cols) == (2, 2)


def test_unknown_family_reads_nothing() -> None:
    facts = source_facts("pdf", "pdf", b"%PDF-1.4")
    assert facts.ok and facts.headings is None


def test_pdf_page_count_reads_the_page_tree() -> None:
    import zlib

    from s3.sourcefacts import pdf_page_count
    clear = b"%PDF-1.4\n1 0 obj << /Type /Pages /Kids [3 0 R] /Count 3 >> endobj\n"
    assert pdf_page_count(clear) == 3
    # The tree inside a compressed object stream, as Aspose writes it; the
    # largest /Count is the root's.
    body = zlib.compress(b"<< /Count 955 /Kids [4 0 R] /Type /Pages >> << /Type /Pages /Count 12 >>")
    packed = b"%PDF-1.5\n7 0 obj << /Type /ObjStm /N 2 /Filter /FlateDecode >> stream\n" + body + b"\nendstream"
    assert pdf_page_count(packed) == 955
    assert pdf_page_count(b"%PDF-1.4 no tree") == 0


def test_encrypted_package_is_an_ole2_file_under_a_zip_container_name() -> None:
    ole2 = b"\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1" + b"\x00" * 504
    assert source_facts("xlsx", "sheet", ole2).encrypted_package
    assert not source_facts("xls", "sheet", ole2).encrypted_package
    assert not source_facts("xlsx", "sheet", b"PK\x03\x04").encrypted_package
