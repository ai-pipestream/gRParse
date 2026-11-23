"""eval/suites/history.py, compare.py, metrics.py and stack.py: a run folder and the regression rules."""

from __future__ import annotations

import csv
import json
import tempfile
from pathlib import Path

from suites import compare, history, stack
from suites.tests.runner_fixtures import corpus, journal_line, parse_run, score_dir

FILES = ["a/one.pdf", "a/two.pdf", "b/three.pdf"]


def text_score(root: Path, name: str, recall: float, leaked: int = 0) -> Path:
    summary = {"reference_words_in_candidate": recall, "candidate_words_in_reference": 0.99,
               "paragraph_order": 0.95, "leaked_words": leaked}
    docs = [{"doc": "a/one", "recall": recall, "precision": 0.99, "leaked_words": leaked, "paragraph_order": 0.95}]
    return score_dir(root, name, summary, docs)


def recorded(root: Path, name: str, lines: list[dict], started: str, recall: float = 0.98,
             flavor: str = "cpu", fallbacks: int | None = None, leaked: int = 0) -> str:
    folder = history.record(root / "results", "acm-text", "krick", root / "corpus" / "v1",
                            parse_run(root, name, lines, started=started), text_score(root, name + "-score", recall, leaked),
                            flavor, fallbacks)
    return folder.name


def setup(root: Path) -> str:
    corpus(root, FILES)
    base = recorded(root, "base", [journal_line(f) for f in FILES], "2026-11-23T01:00:00.000Z")
    history.set_baseline(root / "results", "acm-text", "krick", base, "first run on v1")
    return base


def test_record_writes_the_run_folder() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        base = setup(root)
        folder = history.run_dir(root / "results", "acm-text", "krick", base)
        run = json.loads((folder / "run.json").read_text())
        assert run["corpus"]["files"] == 3 and run["grparse"]["commit"] == "c" * 40
        assert run["images"]["grparse"]["repo_digests"] == ["pipestreamai/grparse@sha256:" + "2" * 64]
        assert {m["name"]: m["value"] for m in run["metrics"]}["reference_words_in_candidate"] == 0.98
        assert run["classes"] == {"a": {"evaluated": 2, "clean": 2}, "b": {"evaluated": 1, "clean": 1}}
        rows = list(csv.DictReader((folder / "files.tsv").open(), delimiter="\t"))
        assert rows[0]["relpath"] == "a/one.pdf" and rows[0]["recall"] == "0.98" and rows[1]["recall"] == ""
        assert (folder / "parse" / "results.jsonl").is_file() and (folder / "score" / "results.json").is_file()
        assert "# acm-text on krick" in (folder / "report.md").read_text()
        assert history.baseline_for(root / "results", "acm-text", "krick")["run_id"] == base


def test_an_identical_run_passes() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        cand = recorded(root, "cand", [journal_line(f) for f in FILES], "2026-11-24T01:00:00.000Z")
        code, verdict = compare.compare(root / "results", "acm-text", "krick", cand, None)
        assert code == 0 and verdict["passed"], verdict
        assert (history.run_dir(root / "results", "acm-text", "krick", cand) / "compare.md").is_file()


def test_a_file_from_clean_to_failing_fails_even_when_the_class_rate_holds() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus(root, FILES)
        lines = [journal_line("a/one.pdf", ("text_present",)), journal_line("a/two.pdf"), journal_line("b/three.pdf")]
        base = recorded(root, "base", lines, "2026-11-23T01:00:00.000Z")
        swapped = [journal_line("a/one.pdf"), journal_line("a/two.pdf", ("text_present",)), journal_line("b/three.pdf")]
        cand = recorded(root, "cand", swapped, "2026-11-24T01:00:00.000Z")
        code, verdict = compare.compare(root / "results", "acm-text", "krick", cand, base)
        rules = {r["rule"]: r for r in verdict["rules"]}
        assert code == 1
        assert not rules["no file from clean to failing"]["passed"]
        assert rules["no file from clean to failing"]["items"] == ["a/two.pdf (success: text_present)"]
        assert rules["clean rate per class not lower"]["passed"]


def test_battery_rule_ignores_warnings_typed() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        cand = recorded(root, "cand", [journal_line("a/one.pdf", ("warnings_typed",)), journal_line("a/two.pdf"),
                                       journal_line("b/three.pdf")], "2026-11-24T01:00:00.000Z")
        assert compare.compare(root / "results", "acm-text", "krick", cand, None)[0] == 0


def test_a_missing_file_and_a_lower_class_rate_fail() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        cand = recorded(root, "cand", [journal_line("a/one.pdf"), journal_line("a/two.pdf")], "2026-11-24T01:00:00.000Z")
        _, verdict = compare.compare(root / "results", "acm-text", "krick", cand, None)
        rules = {r["rule"]: r for r in verdict["rules"]}
        assert rules["no file from clean to failing"]["items"] == ["b/three.pdf (missing: -)"]
        assert rules["clean rate per class not lower"]["items"] == ["b: 1/1 -> 0/0"]


def test_scores_use_the_default_tolerance_until_noise_is_measured() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        lines = [journal_line(f) for f in FILES]
        small = recorded(root, "small", lines, "2026-11-24T01:00:00.000Z", recall=0.979)
        assert compare.compare(root / "results", "acm-text", "krick", small, None)[0] == 0
        large = recorded(root, "large", lines, "2026-11-25T01:00:00.000Z", recall=0.97)
        code, verdict = compare.compare(root / "results", "acm-text", "krick", large, None)
        assert code == 1 and "noise not measured" in verdict["rules"][2]["items"][0]
        more_leaks = recorded(root, "leaks", lines, "2026-11-26T01:00:00.000Z", leaked=1)
        assert compare.compare(root / "results", "acm-text", "krick", more_leaks, None)[0] == 1
        history.write_tsv(root / "results" / "noise.tsv", history.NOISE_FIELDS,
                          [{"suite": "acm-text", "host": "krick", "metric": "reference_words_in_candidate",
                            "noise": "0.006", "runs": "3", "note": "3 identical runs"}])
        assert compare.compare(root / "results", "acm-text", "krick", large, None)[0] == 0


def test_an_accelerator_run_needs_zero_measured_fallbacks() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        lines = [journal_line(f) for f in FILES]
        for started, fallbacks, expected in (("2026-11-24T01:00:00.000Z", None, 1), ("2026-11-25T01:00:00.000Z", 2, 1),
                                             ("2026-11-26T01:00:00.000Z", 0, 0)):
            cand = recorded(root, f"cand{started[8:10]}", lines, started, flavor="cuda", fallbacks=fallbacks)
            assert compare.compare(root / "results", "acm-text", "krick", cand, None)[0] == expected


def test_a_target_metric_must_improve_beyond_tolerance() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        setup(root)
        lines = [journal_line(f) for f in FILES]
        same = recorded(root, "same", lines, "2026-11-24T01:00:00.000Z")
        assert compare.compare(root / "results", "acm-text", "krick", same, None, "reference_words_in_candidate")[0] == 1
        better = recorded(root, "better", lines, "2026-11-25T01:00:00.000Z", recall=0.99)
        assert compare.compare(root / "results", "acm-text", "krick", better, None, "reference_words_in_candidate")[0] == 0


def test_no_baseline_or_another_corpus_is_not_comparable() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus(root, FILES)
        run = recorded(root, "only", [journal_line(f) for f in FILES], "2026-11-23T01:00:00.000Z")
        assert compare.compare(root / "results", "acm-text", "krick", run, None)[0] == 2
        other = root / "other"
        other.mkdir()
        corpus(other, FILES[:2])
        second = history.record(root / "results", "acm-text", "krick", other / "corpus" / "v1",
                                parse_run(other, "p", [journal_line(f) for f in FILES[:2]]),
                                text_score(other, "s", 0.98), "cpu", None).name
        code, verdict = compare.compare(root / "results", "acm-text", "krick", second, run)
        assert code == 2 and "not compared" in verdict["error"]


def test_a_run_folder_is_written_once() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus(root, FILES)
        recorded(root, "one", [journal_line(f) for f in FILES], "2026-11-23T01:00:00.000Z")
        try:
            recorded(root, "two", [journal_line(f) for f in FILES], "2026-11-23T01:00:00.000Z")
        except SystemExit as error:
            assert "already exists" in str(error)
        else:
            raise AssertionError("a run folder was overwritten")


def test_stack_links_candidates_and_reads_fallbacks() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        run = parse_run(root, "p", [journal_line("a/one.pdf"), dict(journal_line("b/two.pdf"), artifact_json=None)])
        (run / "outputs" / "aa" / "a").mkdir(parents=True)
        (run / "outputs" / "aa" / "a" / "one.pdf.json").write_text("{}")
        assert stack.candidates(run, root / "cand") == (1, 1)
        assert (root / "cand" / "a" / "one.json").read_text() == "{}"
    text = ('# TYPE grparse_ort_ep_fallbacks_total counter\n'
            'grparse_ort_ep_fallbacks_total{model="layout",ep="cuda"} 0\n'
            'grparse_ort_ep_fallbacks_total{model="ocr",ep="cuda"} 3\n')
    assert stack.fallback_total(text) == 3
    assert stack.fallback_total("other_metric 1\n") is None


def test_wrong_column_cells_may_not_rise_above_the_baseline() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus(root, FILES)
        lines = [journal_line(f) for f in FILES]

        def table_run(run_name: str, started: str, flagged: int) -> str:
            summary = {"content": {"f1": 0.8}, "position": {"f1": 0.7}, "wrong_column": {"flagged_cells": flagged}}
            score = score_dir(root, run_name + "-score", summary, [])
            return history.record(root / "results", "acm-table", "krick", root / "corpus" / "v1",
                                  parse_run(root, run_name, lines, started=started), score, "cpu", None).name

        base = table_run("base", "2026-11-23T01:00:00.000Z", 228)
        fewer = table_run("fewer", "2026-11-24T01:00:00.000Z", 200)
        more = table_run("more", "2026-11-25T01:00:00.000Z", 229)
        code, verdict = compare.compare(root / "results", "acm-table", "krick", fewer, base)
        assert code == 0, verdict
        code, verdict = compare.compare(root / "results", "acm-table", "krick", more, base)
        rules = {r["rule"]: r for r in verdict["rules"]}
        assert code == 1 and rules["wrong_column_cells not above baseline"]["detail"] == "228 -> 229"


def test_noise_is_the_spread_of_identical_runs_and_names_flaky_files() -> None:
    from suites import noise

    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        corpus(root, FILES)
        ids = [recorded(root, "r1", [journal_line(f) for f in FILES], "2026-11-23T01:00:00.000Z", recall=0.980),
               recorded(root, "r2", [journal_line("a/one.pdf", ("text_present",)), journal_line("a/two.pdf"),
                                     journal_line("b/three.pdf")], "2026-11-23T02:00:00.000Z", recall=0.983),
               recorded(root, "r3", [journal_line(f) for f in FILES], "2026-11-23T03:00:00.000Z", recall=0.981)]
        found, flips = noise.measure(root / "results", "acm-text", "krick", ids, "3 runs")
        assert found["reference_words_in_candidate"] == 0.003 and found["paragraph_order"] == 0.0
        assert flips == ["a/one.pdf"]
        assert history.noise_for(root / "results", "acm-text", "krick")["reference_words_in_candidate"] == 0.003
        other = root / "o"
        other.mkdir()
        changed = history.record(root / "results", "acm-text", "krick", root / "corpus" / "v1",
                                 parse_run(other, "p", [journal_line(f) for f in FILES], commit="e" * 40,
                                           started="2026-11-23T04:00:00.000Z"),
                                 text_score(other, "s", 0.98), "cpu", None).name
        try:
            noise.measure(root / "results", "acm-text", "krick", [ids[0], changed], "")
        except SystemExit as error:
            assert "not noise" in str(error)
        else:
            raise AssertionError("runs on another commit were taken as noise")
