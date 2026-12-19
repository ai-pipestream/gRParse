# Real forms, field by field

The fixtures of `form-keying-real-forms-test` (`tests/form_keying_real_forms_test.cpp`).
The test puts 13 public forms through the geometric keying the way a parse
does and compares the key of every one of their 1,207 fields with `keys.tsv`.

## The recordings

For each form, what a parse had in hand when it reached the keying:

| File | What it holds |
| --- | --- |
| `<form>.document.pb.gz` | The parsed `Document` before its widgets were folded in (layout, text and tables as the models read them). |
| `<form>.forms.pbs.gz` | The PDF backend's answer to the widget call. |
| `<form>.content.pbs.gz` | The PDF backend's answer to the call for what is printed on the widget pages (text cells and painted paths). |

A `.pbs` file is the messages of one answer stream, each after its length in
four bytes, big end first. All files are gzip.

The forms are the 13 files listed with their addresses and checksums in
`../fixtures/real-sources.tsv`. They were parsed on 2026-12-12 by the CPU image
built from commit d577b5f with the PDFium backend at a7a7e73 (27 pages with
widgets). The no-fold documents of Form 1040-ES, Form 2848, Form 8949,
Form SS-4 and Form W-9 were recorded again on 2026-12-13 by the image built
from commit 3eeb1a1 with the PDFium backend at 966ef7f, once the table path
read a ruled grid from its printed rules (#565): only their tables changed,
and every backend answer of the 13 forms came out byte for byte the same.
The test serves the two backend answers from an in-process backend,
so no model and no PDF engine runs in it; everything after the fetch is the
code a parse runs.

## keys.tsv

One row per widget, tab separated:

| Column | Meaning |
| --- | --- |
| `form`, `page` | The form and the page of the widget, counted from 1. |
| `box` | The widget on the page: left, top, right, bottom in points from the top-left corner. Rows are matched by form, page and box, because many widgets have no name. |
| `widget` | The widget's field name, for the reader. |
| `verdict` | See below. |
| `key` | The key the keying gives the field. Empty: no key. |
| `reference` | The key the reference keying gave the same widget (see `docs/DOCLING-PARITY.md`). Empty: no key, or the reference does not list the widget. |
| `why` | The reason for the verdict. Required for every verdict but `same` and `same-right`. |
| `hint` | The hint the keying gives the field: the head along the other axis of a grid of like fields (the column over a field named by its row). Empty: no hint. Read against the form, see Hints below; the column has no verdict of its own. |

| Verdict | Meaning |
| --- | --- |
| `same` | The key equals the reference's (quotes, dashes and white space aside). **Not read against the printed form**: equal is not the same as right. A row that moved onto the reference's key comes out like this until it is read. |
| `same-right` | The key equals the reference's and was read against the form: it names the field. |
| `same-wrong` | The key equals the reference's and was read against the form: it does not name the field. |
| `wording` | Both took the same printed label, cut or spelled differently. |
| `ours` | The key names the field and the reference's does not (or the reference has none). |
| `reference` | The reference's key names the field and this one does not. These are open defects. |
| `partial` | Each names the field in part. |
| `neither` | Neither names the field. |

Every row that is not `same` was read against the printed form; since
2026-12-12 that is every row. What counts as naming the field: the label
printed for it, whole or cut where the cut still says what goes in the
field. An option's own words ("Yes", "Checking") name a check box, a
sub-label names a box under a line ("Agricultural"), and the rows of a list
are named by the heading of their part. These do not name a field: the words
after a check box alone ("Check here.") where the line before it says what
is checked, the head of a column where the rows have labels of their own, a
heading, note or neighbouring label where the field's label is printed
elsewhere, the number of a line, and no key at all where a label is
printed. A field with no key and no printed label is `same-right`.

Form 8949 is a ruled grid of eight columns whose rows have no label of
their own, so each field is named by the head of its column, and each field
of the totals row by the row's label with the head of its column as hint.
Until the table path read the grid from its printed rules it found seven
columns where eight are printed, and 186 of its 202 rows were `reference`,
`neither` or `same-wrong`; since 2026-12-13 every row names its field. 17
rows are `wording`: the reference puts the line number 1 before the head
of column (a), and joins to the head of column (f) the words of the column
before it.

## Hints

A hint is right when it is the head of the field's row or column on the
printed form (the person a column of a grid of persons is for, `Column 1`,
the list a document belongs to) or the question a block of check boxes
answers (`9a Type of entity`). The label of another line, a note, the
heading of a part and a text in the margin are no heads, however near.

All hints were read against the forms on 2026-12-12. The keying then gave
131, of which 62 were right and 69 were not (83 of the 131 equalled the
reference's): a column of amounts hinted by the label of the line printed
over it, check boxes by the label of the box under them, the fields of
Form SS-4 by `Type or print clearly.` from the margin. With
`AssignOptions::hint_heads` a hint stays only where it is such a head. One
wrong hint was left then, `Spouse itemizes on a separate return` on the
first box of line 12d on page 2 of Form 1040 (the label of the box of line
12b); `AssignOptions::option_labels` gives that label to its own box, and
`keys.tsv` had the 62 right hints and no other. The grid of Form 8949 read
from its printed rules adds 11: the heads of the columns of the totals row
of Form 8949 (10) and of the total of page 13 of Form 1040-ES (1).

Not read: whether a field without a hint should have one. The check boxes
of rows 5 to 7 of the dependents grid of Form 1040, for one, are told
apart only by their column and carry no hint.

## What fails the test

- A field whose key is not the one in `keys.tsv`, whichever way it moved. A
  change to the keying therefore shows every field it touches.
- A field whose hint is not the one in `keys.tsv`.
- A widget that is not in the table, or a row without a widget.
- A row whose key differs from the reference's without a verdict from the
  list and a reason, and a `same`, `same-right` or `same-wrong` row whose
  keys differ.

## After a change to the keying

1. Run the test with `GRPARSE_FORM_KEYING_REAL_FORMS_WRITE=<path>` set: it
   writes the table with the keys it found to that path instead of comparing.
   Rows whose key moved come out as `same` when they now equal the reference
   and as `unread` otherwise. Every row comes out with the hint it has now:
   compare that column with the old table as well, a hint that moved is a
   change to read like a key that moved.
2. Read every `unread` row against the printed form, give it its verdict and
   reason, and replace `keys.tsv`. `unread` is not a verdict, so the test
   fails until each is read.

A change that turns a `same`, `ours` or `wording` row into another key needs
the same reading: the test does not know which key is right, only that it
moved.

New recordings are needed only when the layout models or the backend's
answers change. They are the no-fold document and the two backend streams of
a parse of each form; nothing in them depends on the keying.
