#!/usr/bin/env python3
"""Generate ``ruled-table.pdf``: a table drawn with rules, read on the CV route.

    uv run python eval/scorecard/fixtures/ruled_table_pdf.py [out_dir]

One born-digital Letter page: a title, a sentence, and a ledger whose grid is
stated by its printed rules and by nothing else. The table has the shapes a
structure model reading the raster gets wrong on ruled forms:

- no outer frame: the first and last column are open towards the margins;
- a two-row header in which six headers run down both rows and one
  ("Adjustment, if any") spans two columns over their own sub-headers, so
  the rule between those two columns starts under the spanning header;
- header text wrapped over two lines in narrow columns;
- a totals row whose label spans the first three columns.

The PDF is written here byte by byte with the standard library (Helvetica
from the standard 14, stroked paths, no dates, no document id), so the same
script always gives the same bytes. The scorecard sends it with the CV
collector named (``collectors`` in corpus.json): on the default route a
born-digital PDF takes the inspector's fast path and never reaches the table
structure pass this fixture is for.
"""

from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_OUT = HERE.parents[2] / "tests" / "golden" / "corpus"
NAME = "ruled-table.pdf"

PAGE_WIDTH = 612
PAGE_HEIGHT = 792
TITLE = "Equipment Disposal Ledger"
INTRO = (
    "Every item retired during the year is listed once, with the dates it was held",
    "and the amounts that enter the yearly statement.",
)
CLOSING = "Keep this ledger with the yearly statement for seven years."

# Column edges, left to right; the outer two are margins, not rules.
COLUMNS = (36, 173, 223, 274, 338, 403, 446, 511, 576)
TABLE_TOP = 650
HEADER_ROW = 24
BODY_ROW = 22
# (lines of the header cell, first column, columns spanned, header rows spanned)
HEADERS = (
    (("(a) Description of item", "(Example: 2 laptops)"), 0, 1, 2),
    (("(b) Date", "acquired"), 1, 1, 2),
    (("(c) Date", "disposed of"), 2, 1, 2),
    (("(d) Proceeds", "(sale price)"), 3, 1, 2),
    (("(e) Cost or", "other basis"), 4, 1, 2),
    (("Adjustment, if any",), 5, 2, 1),
    (("(h) Gain", "or (loss)"), 7, 1, 2),
)
SUB_HEADERS = ((("(f) Code",), 5), (("(g) Amount",), 6))
BODY = (
    ("12 laptops", "03/14/2021", "02/02/2024", "1,800.00", "9,600.00", "W", "150.00", "(7,650.00)"),
    ("Plotter", "07/01/2019", "02/20/2024", "400.00", "3,200.00", "", "", "(2,800.00)"),
    ("Delivery van", "11/23/2018", "05/09/2024", "7,500.00", "21,000.00", "B", "(500.00)", "(14,000.00)"),
    ("Server rack", "01/15/2020", "06/30/2024", "950.00", "4,100.00", "", "", "(3,150.00)"),
    ("40 office chairs", "09/09/2017", "08/12/2024", "600.00", "5,200.00", "", "", "(4,600.00)"),
    ("Forklift", "04/04/2016", "10/01/2024", "6,250.00", "18,400.00", "N", "250.00", "(11,900.00)"),
)
TOTALS = ("2 Totals. Add the amounts in columns (d), (e), (g) and (h)", "11,500.00", "61,500.00", "",
          "(100.00)", "(44,100.00)")


def _escape(text: str) -> str:
    return text.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


def _text(x: float, y: float, size: float, text: str, bold: bool = False) -> str:
    font = "F2" if bold else "F1"
    return f"BT /{font} {size} Tf {x} {y} Td ({_escape(text)}) Tj ET\n"


def _line(x0: float, y0: float, x1: float, y1: float) -> str:
    return f"{x0} {y0} m {x1} {y1} l S\n"


def content() -> str:
    """The page's content stream: text first, then the rules."""
    out = [_text(36, 730, 18, TITLE, bold=True)]
    for index, line in enumerate(INTRO):
        out.append(_text(36, 704 - 13 * index, 10, line))

    header_bottom = TABLE_TOP - 2 * HEADER_ROW
    for lines, column, _, rows in HEADERS:
        top = TABLE_TOP
        bottom = top - rows * HEADER_ROW
        first = (top + bottom) / 2 + 4.5 * (len(lines) - 1) - 2.5
        for index, line in enumerate(lines):
            out.append(_text(COLUMNS[column] + 3, first - 9 * index, 7, line, bold=True))
    for lines, column in SUB_HEADERS:
        out.append(_text(COLUMNS[column] + 3, TABLE_TOP - HEADER_ROW - HEADER_ROW / 2 - 2.5, 7,
                         lines[0], bold=True))
    for row, values in enumerate(BODY):
        baseline = header_bottom - row * BODY_ROW - 14
        for column, value in enumerate(values):
            if value:
                out.append(_text(COLUMNS[column] + 3, baseline, 8, value))
    totals_top = header_bottom - len(BODY) * BODY_ROW
    totals_bottom = totals_top - BODY_ROW
    out.append(_text(COLUMNS[0] + 3, totals_top - 14, 8, TOTALS[0], bold=True))
    for offset, value in enumerate(TOTALS[1:]):
        if value:
            out.append(_text(COLUMNS[3 + offset] + 3, totals_top - 14, 8, value))
    out.append(_text(36, totals_bottom - 30, 10, CLOSING))

    out.append("0.75 w 0 G\n")
    left, right = COLUMNS[0], COLUMNS[-1]
    # Across: over and under the header, under every body row, under the
    # totals; the rule under the spanning header covers its two columns only.
    out.append(_line(left, TABLE_TOP, right, TABLE_TOP))
    out.append(_line(COLUMNS[5], TABLE_TOP - HEADER_ROW, COLUMNS[7], TABLE_TOP - HEADER_ROW))
    for row in range(len(BODY) + 2):
        y = header_bottom - row * BODY_ROW
        out.append(_line(left, y, right, y))
    # Down: every inner column edge. The one between (f) and (g) starts under
    # the spanning header; the two inside the totals label stop above it.
    for index, x in enumerate(COLUMNS[1:-1], start=1):
        top = TABLE_TOP - HEADER_ROW if index == 6 else TABLE_TOP
        bottom = totals_top if index in (1, 2) else totals_bottom
        out.append(_line(x, top, x, bottom))
    return "".join(out)


def render() -> bytes:
    """The whole PDF: five objects and a cross-reference table."""
    stream = content().encode("latin-1")
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {PAGE_WIDTH} {PAGE_HEIGHT}] "
         "/Resources << /Font << /F1 5 0 R /F2 6 0 R >> >> /Contents 4 0 R >>").encode(),
        b"<< /Length " + str(len(stream)).encode() + b" >>\nstream\n" + stream + b"endstream",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >>",
    ]
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = []
    for number, body in enumerate(objects, start=1):
        offsets.append(len(out))
        out += f"{number} 0 obj\n".encode() + body + b"\nendobj\n"
    xref = len(out)
    out += f"xref\n0 {len(objects) + 1}\n".encode() + b"0000000000 65535 f \n"
    for offset in offsets:
        out += f"{offset:010d} 00000 n \n".encode()
    out += (f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n").encode()
    return bytes(out)


def main() -> int:
    out_dir = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else DEFAULT_OUT
    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / NAME
    target.write_bytes(render())
    print(f"wrote {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
