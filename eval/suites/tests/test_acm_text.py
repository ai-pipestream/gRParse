"""eval/suites/acm_text: the difference catalog, word agreement, leaked words and paragraph order."""

from __future__ import annotations

from suites import runs
from suites.acm_text import diff_catalog, words
from suites.tests.fixtures import cell, doc, prov, table, text_item


def catalog_of(candidate: dict, reference: dict) -> dict[str, int]:
    loaded = runs.Loaded(pairs=[runs.DocPair("a", candidate, reference)])
    return {r["category"]: r["count"] for r in diff_catalog.catalog(loaded)}


def test_text_kind_names_the_normalisations() -> None:
    assert diff_catalog.text_kind("same", "same") is None
    assert diff_catalog.text_kind("nar￾ ratives", "nar ratives") == "text: differs only in U+FFFE soft-hyphen markers"
    assert diff_catalog.text_kind("CIKM ’26 07–11", "CIKM '26 07-11") == "text: differs only in quotes + dashes/minus"
    assert diff_catalog.text_kind("a b c", "c b a") == "text: same words, different order"
    assert diff_catalog.text_kind("x = 1", "") == "text: Docling text empty, gRParse has text"


def test_panel_caption_against_picture_text_is_known_structure() -> None:
    figure = text_item("picture", "", (100, 100, 900, 600))
    ours = doc([text_item("caption", "(a) Data", (120, 610, 300, 630), "#/pictures/0")], pictures=[figure])
    ref = doc([text_item("text", "(a) Data", (120, 610, 300, 630), "#/pictures/0")], pictures=[dict(figure)])
    rows = catalog_of(ours, ref)
    assert rows.get("known structure: gRParse picture caption vs Docling text child of the picture") == 1
    assert not any(k.startswith("label:") for k in rows)


def test_a_body_caption_against_text_stays_a_label_difference() -> None:
    rows = catalog_of(doc([text_item("caption", "Figure 1: x", (100, 100, 900, 130))]),
                      doc([text_item("text", "Figure 1: x", (100, 100, 900, 130))]))
    assert rows == {"label: gRParse caption vs Docling text": 1}


def test_themes_split_labels_from_known_structure() -> None:
    rows = [{"category": "label: gRParse title vs Docling section_header", "count": 3},
            {"category": "known structure: gRParse picture caption vs Docling text child of the picture", "count": 5}]
    counts = diff_catalog.theme_counts(rows)
    assert counts["7 Labels"] == 3 and counts["7b Known structure (panel captions)"] == 5 and counts["TOTAL"] == 8


def test_word_agreement_runs_both_ways_after_typography_folding() -> None:
    candidate = doc([text_item("text", "the “quick” brown fox", (100, 100, 900, 130))])
    reference = doc([text_item("text", 'the "quick" brown fox jumps', (100, 100, 900, 130)),
                     text_item("page_footer", "7", (100, 950, 120, 960))])
    found = words.agreement(candidate, reference)
    assert (found["matched"], found["candidate_words"], found["reference_words"]) == (4, 4, 6)
    assert found["lost"] == {"jumps": 1, "7": 1} and not found["extra"]


def test_words_on_another_page_do_not_count() -> None:
    candidate = doc([text_item("text", "alpha", (100, 100, 900, 130), page=2)], pages=2)
    reference = doc([text_item("text", "alpha", (100, 100, 900, 130))], pages=2)
    assert words.agreement(candidate, reference)["matched"] == 0


def test_words_placed_on_no_page_still_count_against_precision() -> None:
    placed = text_item("text", "alpha", (100, 100, 900, 130))
    adrift = text_item("text", "beta gamma", (100, 200, 900, 230)) | {"prov": []}
    grid = table((100, 300, 300, 360), [cell(0, 0, "delta", (110, 310, 190, 328))]) | {"prov": []}
    candidate = doc([placed, adrift], tables=[grid])
    assert words.page_words(candidate) == {1: {"alpha": 1}, 0: {"beta": 1, "gamma": 1, "delta": 1}}
    found = words.agreement(candidate, doc([dict(placed)]))
    assert (found["matched"], found["candidate_words"], found["reference_words"]) == (1, 4, 1)
    assert found["extra"] == {"beta": 1, "gamma": 1, "delta": 1}


def test_an_item_over_a_page_break_splits_by_charspan_even_when_spans_restart() -> None:
    item = text_item("text", "first part second part", (0, 0, 1, 1))
    item["prov"] = [prov((100, 900, 900, 950), 1, [0, 10]), prov((100, 50, 900, 100), 2, [0, 11])]
    assert words.item_pages(doc([], pages=2), item) == {1: "first part", 2: "second part"}


def over_places(text: str, places: list[tuple[int, list[int]]], orig: str | None = None) -> dict:
    """An item whose places are (page, charspan) pairs, one below the other."""
    item = text_item("text", text, (0, 0, 1, 1)) | {"orig": orig or text}
    item["prov"] = [prov((100, 50 + 60 * at, 900, 100 + 60 * at), *place) for at, place in enumerate(places)]
    return item


def test_words_no_charspan_covers_count_on_no_page() -> None:
    text = "alpha beta gamma"
    assert words.item_pages(doc([], pages=3), over_places(text, [(2, [6, 10]), (3, [11, 16])])) == {
        0: "alpha", 2: "beta", 3: "gamma"}
    assert words.item_pages(doc([], pages=3), over_places(text, [(2, [6, 10])])) == {0: "alpha gamma", 2: "beta"}
    # Two boxes for the same words are the same words.
    assert words.item_pages(doc([], pages=3), over_places(text, [(2, [6, 10]), (2, [6, 10])])) == {
        0: "alpha gamma", 2: "beta"}
    # A charspan with nothing but the blank between two words in it has none of them.
    assert words.item_pages(doc([], pages=2), over_places("alpha beta", [(2, [5, 6])])) == {0: "alpha beta"}


def test_a_word_stands_where_a_charspan_has_a_part_of_it() -> None:
    text = "alpha beta gamma"
    assert words.item_pages(doc([], pages=3), over_places(text, [(2, [0, 3]), (3, [11, 16])])) == {
        0: "beta", 2: "alpha", 3: "gamma"}
    assert words.item_pages(doc([], pages=3), over_places(text, [(2, [-4, 5]), (3, [9, 16])])) == {
        2: "alpha", 3: "beta gamma"}


def test_charspans_count_the_text_they_were_written_for() -> None:
    # A word parted at a line's end was put together again, so the text is shorter than what was found.
    repaired = "values losses premiums and commissions"
    found = "val- ues losses prem- iums and commis- sions"
    spans = [(1, [0, 6]), (1, [7, 13]), (1, [14, 22]), (1, [23, 38])]
    assert words.item_pages(doc([]), over_places(repaired, spans, found)) == {1: repaired}
    over_a_break = [(1, [0, 13]), (2, [14, 38])]
    assert words.item_pages(doc([], pages=2), over_places(repaired, over_a_break, found)) == {
        1: "values losses", 2: "premiums and commissions"}
    # The same where the last place was left out, and where the charspans' end is an end of both strings.
    assert words.item_pages(doc([], pages=2), over_places(repaired, [(1, [0, 13]), (2, [14, 26])], found)) == {
        0: "commissions", 1: "values losses", 2: "premiums and"}
    assert words.item_pages(doc([]), over_places("imbalance of a b", [(1, [0, 16])], "imbal- ance of a b")) == {
        1: "imbalance of a b"}
    # A list item's marker is left out of its text, and its charspans count what was found with it.
    marked = [(1, [0, 3]), (2, [4, 14])]
    assert words.item_pages(doc([], pages=2), over_places("first part", marked, "(a) first part")) == {
        1: "(a)", 2: "first part"}
    assert words.item_pages(doc([]), over_places("first part", [(1, [0, 14])], "(a) first part")) == {
        1: "first part"}


def test_a_letter_between_two_charspans_is_no_lost_word() -> None:
    # Two lines were joined inside a word, and the charspans leave room for a blank there.
    text = "fix an imbalance here"
    assert words.item_pages(doc([]), over_places(text, [(1, [0, 10]), (1, [11, 21])])) == {1: text}
    assert words.item_pages(doc([], pages=2), over_places(text, [(1, [0, 10]), (2, [11, 21])])) == {
        1: "fix an imb", 2: "alance here"}


def test_a_charspan_with_no_characters_states_nothing_and_loses_no_words() -> None:
    text = "first part second part"
    silent = over_places(text, [(1, [0, 0]), (2, [0, 0])])
    assert words.item_pages(doc([], pages=2), silent) == {1: text}
    # What the places that do state their characters leave out stands at the one that does not.
    half_silent = over_places(text, [(1, [0, 0]), (2, [11, 22])])
    assert words.item_pages(doc([], pages=2), half_silent) == {1: "first part", 2: "second part"}
    # The words of a page keep their order whichever of its places they stand at.
    assert words.item_pages(doc([]), over_places(text, [(1, [0, 0]), (1, [6, 10])])) == {1: text}
    # A charspan past the end of the text has no characters either.
    assert words.item_pages(doc([], pages=2), over_places(text, [(2, [40, 60])])) == {2: text}
    assert words.item_pages(doc([], pages=2), over_places(text, [(1, [0, 10]), (2, [40, 60])])) == {
        1: "first part", 2: "second part"}


def test_table_cells_count_as_words_and_body_text_inside_a_table_leaks() -> None:
    cells = [cell(0, 0, "Model", (110, 210, 190, 228)), cell(0, 1, "F1", (210, 210, 290, 228))]
    candidate = doc([text_item("text", "Model F1", (110, 210, 290, 228)),
                     text_item("caption", "Table 1: scores", (110, 190, 400, 205))],
                    tables=[table((100, 200, 300, 260), cells)])
    leaked = words.leaked_words(candidate)
    assert leaked["items"] == 1 and leaked["words"] == 2
    reference = doc([], tables=[table((100, 200, 300, 260), list(cells))])
    found = words.agreement(candidate, reference)
    assert found["reference_words"] == 2 and found["matched"] == 2 and found["extra"] == {"model": 1, "f1": 1, "table": 1, "1": 1, "scores": 1}


def test_paragraph_order_counts_reordered_words_apart_from_exact_pairs() -> None:
    candidate = doc([text_item("text", "one two three four", (100, 100, 900, 130)),
                     text_item("text", "same words here", (100, 300, 900, 330))])
    reference = doc([text_item("text", "three four one two", (100, 100, 900, 130)),
                     text_item("text", "same words here", (100, 300, 900, 330))])
    found = words.word_order(candidate, reference)
    assert found["pairs"] == 2 and found["exact"] == 1 and found["same_words_reordered"] == 1
    assert found["order_sum"] == 1.5  # two of four words line up in the reordered pair


def test_score_documents_summarises_every_pair() -> None:
    a = doc([text_item("text", "alpha beta", (100, 100, 900, 130))])
    scored = words.score_documents([runs.DocPair("x", a, a)])
    s = scored["summary"]
    assert s["reference_words_in_candidate"] == s["candidate_words_in_reference"] == s["paragraph_order"] == 1.0
    assert scored["documents"][0]["doc"] == "x"
