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
widgets). The test serves the two backend answers from an in-process backend,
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
| `why` | The reason for the verdict. Required for every verdict but `same`. |

| Verdict | Meaning |
| --- | --- |
| `same` | The key equals the reference's (quotes, dashes and white space aside). **Not read against the printed form**: equal is not the same as right. |
| `same-wrong` | The key equals the reference's and was read against the form: it does not name the field. |
| `wording` | Both took the same printed label, cut or spelled differently. |
| `ours` | The key names the field and the reference's does not (or the reference has none). |
| `reference` | The reference's key names the field and this one does not. These are open defects. |
| `partial` | Each names the field in part. |
| `neither` | Neither names the field. |

Every row that is not `same` was read against the printed form. The 39
`reference` rows and the 68 `neither` rows of Form 8949 come from its table
grid, which the table path reads with seven columns where eight are printed;
they change when the grid is read from the printed rules.

## What fails the test

- A field whose key is not the one in `keys.tsv`, whichever way it moved. A
  change to the keying therefore shows every field it touches.
- A widget that is not in the table, or a row without a widget.
- A row whose key differs from the reference's without a verdict from the
  list and a reason, and a `same` row whose keys differ.

## After a change to the keying

1. Run the test with `GRPARSE_FORM_KEYING_REAL_FORMS_WRITE=<path>` set: it
   writes the table with the keys it found to that path instead of comparing.
   Rows whose key moved come out as `same` when they now equal the reference
   and as `unread` otherwise.
2. Read every `unread` row against the printed form, give it its verdict and
   reason, and replace `keys.tsv`. `unread` is not a verdict, so the test
   fails until each is read.

A change that turns a `same`, `ours` or `wording` row into another key needs
the same reading: the test does not know which key is right, only that it
moved.

New recordings are needed only when the layout models or the backend's
answers change. They are the no-fold document and the two backend streams of
a parse of each form; nothing in them depends on the keying.
