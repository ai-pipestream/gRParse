"""eval/suites/vlm: TEDS, page scoring against truth, request options and the history record."""

from __future__ import annotations

import csv
import json
import tempfile
from pathlib import Path

from suites import compare, frozen, history
from suites.vlm import run, score, teds


def grid(rows: list[list[str]], spans: dict[tuple[int, int], int] | None = None) -> dict:
    cells = []
    for r, row in enumerate(rows):
        for c, text in enumerate(row):
            width = (spans or {}).get((r, c), 1)
            cells.append({"start_row_offset_idx": r, "end_row_offset_idx": r + 1, "start_col_offset_idx": c,
                          "end_col_offset_idx": c + width, "text": text})
    return {"table_cells": cells}


def test_levenshtein_and_normalisation() -> None:
    assert teds.levenshtein("kitten", "sitting") == 3
    assert teds.normalized_distance("", "") == 0.0 and teds.normalized_distance("ab", "") == 1.0
    assert teds.norm_text("  **Bold**  <b>X</b>\u00a0Y ") == "bold x y"


def test_identical_tables_score_one_and_text_counts_only_without_structure_only() -> None:
    truth = grid([["a", "b"], ["1", "2"]])
    assert teds.teds(truth, truth) == 1.0
    typo = grid([["a", "b"], ["1", "3"]])
    assert teds.teds(typo, truth) == 1 - 1 / 7  # one of 7 nodes renamed at distance 1
    assert teds.teds(typo, truth, structure_only=True) == 1.0


def test_a_missing_row_and_a_span_cost_their_edits() -> None:
    truth = grid([["a", "b"], ["1", "2"]])
    assert teds.teds(grid([["a", "b"]]), truth) == 1 - 3 / 7  # delete one tr and its two td
    spanned = grid([["ab"], ["1", "2"]], spans={(0, 0): 2})
    # one td gone (1) and the other renamed across a colspan change (1): 2 of 7
    assert abs(teds.teds(spanned, truth, structure_only=True) - (1 - 2 / 7)) < 1e-12


def test_zhang_shasha_matches_a_hand_count() -> None:
    a = teds.Node("r", children=[teds.Node("x"), teds.Node("y", children=[teds.Node("z")])])
    b = teds.Node("r", children=[teds.Node("y", children=[teds.Node("z")])])
    assert teds.tree_distance(a, b) == 1.0  # delete x
    assert teds.tree_distance(b, a) == 1.0


def page_doc(tables: list[dict], texts: list[str], height: float = 1000.0, top: float = 100.0) -> dict:
    return {"pages": {"1": {"size": {"width": 800, "height": height}}},
            "texts": [{"label": "text", "text": t, "self_ref": f"#/texts/{i}"} for i, t in enumerate(texts)],
            "tables": [dict(data=t, prov=[{"bbox": {"t": top + 300 * i, "b": top + 300 * i + 50, "coord_origin": "TOPLEFT"}}])
                       for i, t in enumerate(tables)], "groups": []}


def response(doc: dict, warnings: list[str] | None = None) -> dict:
    return {"events": [{"pageDocument": {"document": doc, "warnings": [{"code": w} for w in warnings or []]}}],
            "wall_s": 1.5}


def test_score_page_pairs_tables_and_scores_text() -> None:
    truth = page_doc([grid([["a"]]), grid([["b"]])], ["Hello world"])
    row = score.score_page(response(page_doc([grid([["a"]]), grid([["b"]])], ["hello  world"])), truth)
    assert row["teds"] == 1.0 and row["pred_tables"] == 2 and row["text_sim"] == 1.0
    missing = score.score_page(response(page_doc([grid([["a"]])], ["Hello world"])), truth)
    assert missing["teds"] == 0.5 and missing["pred_tables"] == 1  # the unmatched truth table scores 0
    failed = score.score_page({"events": [{"pageRaw": {"error": "boom"}}]}, truth)
    assert not failed["ok"] and failed["teds"] == 0.0 and failed["error"] == "boom"


def test_options_follow_the_reference_harness() -> None:
    assert run.options("single")["nemotronParse"] == {"passes": "NEMOTRON_PARSE_PASSES_SINGLE"}
    assert run.options("double")["nemotronParse"]["cropBatchSize"] == 8
    triple = run.options("triple")["nemotronParse"]
    assert triple["tripleRegions"] == "NEMOTRON_PARSE_TRIPLE_REGIONS_UNION" and triple["cropBatchSize"] == 8
    assert run.options("single")["responseFormat"] == "RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5"


def test_record_writes_a_run_compare_reads() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus = root / "v1"
        (corpus / "docs").mkdir(parents=True)
        (corpus / "docs" / "p1.png").write_bytes(b"png")
        frozen.write_manifest(corpus, "vlm", 1)
        rows = {"p1": {"ok": True, "warnings": [], "teds": 0.9, "teds_s": 0.95, "text_sim": 0.8, "pred_tables": 1,
                       "truth_tables": 1, "wall_s": 1.0}}
        summaries = {"single": score.summary(rows)}
        meta = {"converter_commit": "e8a4a2c", "convert_url": "http://c", "vlm_endpoint": "http://v", "vlm_model": "m"}
        first = run.record(root / "h", "krick-1", corpus, {"single": rows}, summaries, meta, "2026-11-24T01:00:00.000Z")
        recorded = json.loads((first / "run.json").read_text())
        assert {m["name"]: m["value"] for m in recorded["metrics"]}["teds_single"] == 0.9
        assert list(csv.DictReader((first / "files.tsv").open(), delimiter="\t"))[0]["teds_single"] == "0.9000"
        worse = {"p1": dict(rows["p1"], teds=0.8, warnings=["PAGE_WARNING_CODE_NEMOTRON_PASS_INCOMPLETE"])}
        second = run.record(root / "h", "krick-1", corpus, {"single": worse}, {"single": score.summary(worse)}, meta,
                            "2026-11-24T02:00:00.000Z")
        history.set_baseline(root / "h", "vlm", "krick-1", first.name, "first")
        code, verdict = compare.compare(root / "h", "vlm", "krick-1", second.name, None)
        rules = {r["rule"]: r for r in verdict["rules"]}
        assert code == 1 and not rules["no file from clean to failing"]["passed"]
        assert not rules["scores within tolerance"]["passed"] and "no CPU fallback" not in rules
