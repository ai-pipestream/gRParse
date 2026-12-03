"""eval/suites/typography.py and geometry.py."""

from __future__ import annotations

from suites import geometry, typography


def test_typography_folds_only_for_comparison() -> None:
    original = "“Deﬁne” the opti­mal exam- ple — x−y"
    assert typography.words(original) == ["define", "the", "optimal", "example", "x", "y"]
    assert typography.fold("it’s 07–11") == "it's 07-11"
    assert original.startswith("“")  # the input string is untouched


def test_cell_text_ignores_spacing_and_case() -> None:
    assert typography.cell_text(" 0.93 ± 0.01 ") == typography.cell_text("0.93±0.01") == "0 93 0 01"
    assert typography.cell_text("Recall@10") == "recall 10"


def test_bottom_left_boxes_become_top_left_fractions() -> None:
    box = geometry.normalized_box({"l": 100, "t": 900, "r": 300, "b": 800, "coord_origin": "BOTTOMLEFT"}, (1000, 1000))
    assert box == (0.1, 0.1, 0.3, 0.2)


def test_word_boxes_on_one_line_merge_but_columns_stay_apart() -> None:
    doc = {"pages": {"1": {"size": {"width": 1000, "height": 1000}}},
           "texts": []}
    item = {"label": "text", "prov": [
        {"page_no": 1, "bbox": {"l": 100, "t": 100, "r": 150, "b": 110}},
        {"page_no": 1, "bbox": {"l": 155, "t": 100, "r": 200, "b": 110}},
        {"page_no": 1, "bbox": {"l": 600, "t": 100, "r": 650, "b": 110}}]}
    boxes = geometry.item_boxes(doc, item)[1]
    assert len(boxes) == 2 and boxes[0] == (0.1, 0.1, 0.2, 0.11)
    formula = dict(item, label="formula")
    assert len(geometry.item_boxes(doc, formula)[1]) == 1


def test_one_to_one_matching_takes_the_best_overlap_first() -> None:
    left = [(0.0, 0.0, 0.5, 0.5), (0.5, 0.5, 1.0, 1.0)]
    right = [(0.5, 0.5, 1.0, 0.95), (0.0, 0.0, 0.5, 0.45), (0.9, 0.9, 1.0, 1.0)]
    assert geometry.match_one_to_one(left, right) == {0: 1, 1: 0}
    assert geometry.iou((0, 0, 1, 1), (2, 2, 3, 3)) == 0.0
