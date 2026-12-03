"""eval/suites/acm_formula: LaTeX normalisation, box lookup, wins and losses, truth freezing."""

from __future__ import annotations

import tempfile
from pathlib import Path

from suites.acm_formula import latex_norm, score, truth
from suites.tests.fixtures import doc, text_item


def test_normalisation_ignores_what_does_not_change_the_formula() -> None:
    pairs = [(r"\begin{equation} \mathcal{L}_d = \mathcal{L}_r + \beta_c \label{eq:1} \end{equation}",
              r"\[ \mathcal{L}_{d} = \mathcal{L}_{r} + \beta_{c} \tag{9} \]"),
             (r"x \le \text{max}(a,b) \quad", r"x \leq \mathrm{max} ( a , b )"),
             (r"\left( \frac{a}{b} \right)", r"(\dfrac{a}{b})"),
             (r"y_t^\ast = a", r"y_t^* = a \quad (5)")]
    for a, b in pairs:
        assert latex_norm.score(a, b) == (0.0, True), (latex_norm.tokens(a), latex_norm.tokens(b))
    assert latex_norm.score("a + b", "a - b") == (1 / 3, False)
    assert latex_norm.score("", "") == (0.0, False)


def test_a_prose_reply_gives_its_display_block() -> None:
    assert latex_norm.math_from_reply("The formula is:\n\\[ a = b \\]\nwhere a ...").strip() == "a = b"
    assert latex_norm.math_from_reply("```latex\nx^2\n```") == "x^2"


def formula(latex: str, box: tuple, page: int = 1) -> dict:
    return text_item("formula", latex, box, page=page)


TRUTH = [{"id": "p#1", "doc": "p", "page": 1, "box": [0.1, 0.1, 0.5, 0.15], "truth": "a + b = c"},
         {"id": "p#2", "doc": "p", "page": 1, "box": [0.1, 0.3, 0.5, 0.35], "truth": r"\alpha x"},
         {"id": "p#3", "doc": "p", "page": 1, "box": [0.1, 0.5, 0.5, 0.55], "truth": "z"}]


def test_formulas_are_found_by_box_and_scored_side_by_side() -> None:
    candidate = doc([formula("a + b = c", (100, 100, 500, 150)), formula(r"\alpha y", (100, 300, 500, 350)),
                     text_item("text", "z", (100, 500, 500, 550))])
    reference = doc([formula("a + b = d", (100, 102, 500, 152)), formula(r"\alpha x", (100, 300, 500, 350))])
    rows = score.score_formulas(TRUTH, {"p": candidate}, {"p": reference})
    assert [r["outcome"] for r in rows] == ["win", "loss", None]
    assert rows[0]["candidate"]["exact"] and not rows[0]["reference"]["exact"]
    assert rows[2]["candidate"] is None  # a text item at the box is not a formula
    s = score.summary(rows)
    assert (s["wins"], s["losses"], s["ties"], s["neither"]) == (1, 1, 0, 1)
    assert s["candidate"]["scored"] == 2 and s["candidate"]["exact"] == 1 and s["candidate"]["coverage"] == 0.6667


def test_a_formula_on_another_page_or_a_missing_document_has_no_score() -> None:
    elsewhere = doc([formula("a + b = c", (100, 100, 500, 150), page=2)], pages=2)
    rows = score.score_formulas(TRUTH[:1], {"p": elsewhere}, {"p": None})
    assert rows[0]["candidate"] is None and rows[0]["reference"] is None and rows[0]["outcome"] is None


def test_a_side_with_a_score_beats_a_side_without_one() -> None:
    assert score.outcome({"distance": 0.9}, None) == "win"
    assert score.outcome(None, {"distance": 0.0}) == "loss"
    assert score.outcome({"distance": 0.2}, {"distance": 0.2}) == "tie"


def test_truth_freezes_the_matched_item_box_under_the_pdf_key() -> None:
    import json
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        (root / "docs" / "batch").mkdir(parents=True)
        (root / "docs" / "batch" / "A Paper Title.pdf").write_bytes(b"%PDF")
        (root / "run").mkdir()
        matched = doc([text_item("text", "intro", (0, 0, 10, 10)), formula("x", (100, 100, 500, 150))])
        matched["texts"][1]["self_ref"] = "#/texts/1"
        (root / "run" / "A Paper Title.json").write_text(json.dumps(matched))
        pairs = [{"paper": "A Paper Title", "self_ref": "#/texts/1", "arxiv": "2601.00001v1", "orig": "x (1)",
                  "truth": "x", "numbers": ["1"], "env": "equation", "how": "number"}]
        built = truth.build(pairs, root / "run", root / "docs")
        f = built["formulas"][0]
        assert f["doc"] == "batch/A Paper Title" and f["page"] == 1 and f["box"] == [0.1, 0.1, 0.5, 0.15]
        assert f["id"] == "batch/A Paper Title##/texts/1" and f["truth"] == "x"
