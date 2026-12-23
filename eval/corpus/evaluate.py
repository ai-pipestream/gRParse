"""Sends the documents of a corpus through gRParse and the shape battery: one
document, and the whole walk over a bounded pool of workers."""

from __future__ import annotations

import hashlib
import json
import signal
import threading
import time
from collections.abc import Callable
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
from pathlib import Path
from typing import Any

from s3.battery import Matrix, ObjectResult, evaluate, skipped
from s3.checks import ObjectContext
from s3.document import View
from s3.run import convert_object, log
from s3.sourcefacts import pdf_page_count, source_facts

from .analyze import _atomic_write_text
from .config import CorpusConfig
from .journal import JournalRecord
from .metrics import MetricsCollector, normalize_status
from .report import build_corpus_report, write_corpus_report
from .resume import _record_to_object_result, load_resume_journal
from .run_manifest import RunManifest
from .walker import CorpusEntry, walk_corpus


def evaluate_corpus_entry(
    config: CorpusConfig,
    client: Any,
    entry: CorpusEntry,
    *,
    do_sniff: bool,
    run_out: Path,
) -> tuple[JournalRecord, ObjectResult, str | None, str]:
    """Convert and evaluate one local file, writing sharded outputs when enabled."""
    doctype = entry.ext or entry.family or "unknown"
    if entry.family == "ebcdic" and entry.layout_path is None:
        obj_res = skipped(
            entry.relpath,
            entry.ext,
            entry.family,
            entry.size_bytes,
            "no <stem>.layout.json beside the .ebc file",
        )
        try:
            raw_bytes = entry.path.read_bytes()
            input_sha256 = hashlib.sha256(raw_bytes).hexdigest()
        except OSError:
            input_sha256 = ""  # counted as unhashed in the corpus identity
        record = JournalRecord(
            relpath=entry.relpath,
            sha256=input_sha256,
            size_bytes=entry.size_bytes,
            ext=entry.ext,
            family=entry.family,
            doctype=doctype,
            parser_type="none",
            status="skipped",
            raw_status="skipped",
            rpc_error=None,
            elapsed_ms=0.0,
            page_count=0,
            warnings_count=0,
            checks={},
            failed_checks=(),
            output_sha256="",
            artifact_md=None,
            artifact_json=None,
            counts={},
            collectors=(),
            failures=(),
            skipped=obj_res.skipped,
        )
        return record, obj_res, None, f"-- {entry.relpath}: skipped (no layout)"

    data = entry.path.read_bytes()
    input_sha256 = hashlib.sha256(data).hexdigest()
    layout = entry.layout_path.read_bytes() if entry.layout_path is not None else None
    pages_hint = pdf_page_count(data) if entry.ext == "pdf" else 0
    runs, sniff_res, dropped = convert_object(
        client,
        entry.relpath,
        data,
        entry.ext,
        repeat=config.repeat,
        sniff=do_sniff,
        layout=layout,
        timeout=config.deadline_for(pages_hint),
        passwords=config.document_passwords,
        formula_enrichment=config.formula_enrichment,
    )
    note = None
    if dropped:
        note = (
            f"{entry.relpath}: over the unary response limit with every export; "
            f"checked without {', '.join(dropped)}"
        )
    first = runs[0]
    doc_dict = first.document if (first.document and not first.rpc_error) else {}
    view = View(doc_dict) if doc_dict else None
    ctx = ObjectContext(
        key=entry.relpath,
        ext=entry.ext,
        family=entry.family,
        size=entry.size_bytes,
        facts=source_facts(entry.ext, entry.family, data),
        runs=runs,
        sniff=sniff_res,
        view=view,
        calamine_leg=config.calamine_leg,
    )
    del data
    obj_res = evaluate(ctx)

    md_text = first.markdown or (first.exports or {}).get("md", "") or ""
    canonical_export = (first.exports or {}).get("canonical_json", "")
    if canonical_export and not (canonical_export == "{}" and doc_dict):
        json_text = canonical_export if canonical_export.endswith("\n") else canonical_export + "\n"
    elif doc_dict:
        json_text = json.dumps(doc_dict, indent=1, sort_keys=True, ensure_ascii=False) + "\n"
    else:
        json_text = ""

    if not first.rpc_error and (doc_dict or md_text):
        canonical_doc_str = json.dumps(doc_dict, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
        output_sha256 = hashlib.sha256((canonical_doc_str + "\n" + md_text).encode("utf-8")).hexdigest()
    else:
        output_sha256 = ""

    artifact_md: str | None = None
    artifact_json: str | None = None
    if config.save_outputs and not first.rpc_error and (doc_dict or md_text):
        shard = input_sha256[:2]
        rel_md = f"outputs/{shard}/{input_sha256}.md"
        rel_json = f"outputs/{shard}/{input_sha256}.json"
        _atomic_write_text(run_out / rel_md, md_text)
        _atomic_write_text(run_out / rel_json, json_text or "{}\n")
        artifact_md = rel_md
        artifact_json = rel_json

    failed_checks = sorted(name for name, verdict in obj_res.checks.items() if verdict == "fail")
    norm_status = normalize_status(first.status, first.rpc_error, skipped=False)
    warnings_count = len((doc_dict.get("warnings") if isinstance(doc_dict, dict) else None) or [])
    page_count = int(obj_res.counts.get("pages", 0))

    record = JournalRecord(
        relpath=entry.relpath,
        sha256=input_sha256,
        size_bytes=entry.size_bytes,
        ext=entry.ext,
        family=entry.family,
        doctype=doctype,
        parser_type=obj_res.parser_type,
        status=norm_status,
        raw_status=obj_res.status,
        rpc_error=first.rpc_error,
        elapsed_ms=obj_res.elapsed_ms,
        page_count=page_count,
        warnings_count=warnings_count,
        checks=dict(obj_res.checks),
        failed_checks=tuple(failed_checks),
        output_sha256=output_sha256,
        artifact_md=artifact_md,
        artifact_json=artifact_json,
        counts=dict(obj_res.counts),
        collectors=tuple(obj_res.collectors),
        failures=tuple(obj_res.failures),
        skipped="",
    )
    mark = "!!" if failed_checks else "=="
    suffix = f" [{', '.join(failed_checks)}]" if failed_checks else ""
    line = f"{mark} {entry.relpath}: {obj_res.parser_type} {obj_res.status} ({obj_res.elapsed_ms:.0f} ms){suffix}"
    return record, obj_res, note, line


def evaluate_corpus(
    config: CorpusConfig,
    client: Any,
    *,
    run_out: Path,
    results: list[ObjectResult],
    matrix: Matrix,
    notes: list[str],
    metrics: MetricsCollector,
    service: str,
    started: float,
    metrics_url: str | None = None,
    on_start: Callable[[str | None], None] | None = None,
    manifest: RunManifest | None = None,
) -> int:
    """Stream walk_corpus through a bounded ThreadPoolExecutor (max_in_flight = 2 * workers)."""
    run_out.mkdir(parents=True, exist_ok=True)
    journal_path = run_out / "results.jsonl"

    resume_keys: set[tuple[str, int]] = set()
    resumed_count = 0
    if config.resume and journal_path.is_file():
        resume_keys, prior_records = load_resume_journal(journal_path)
        for rec in prior_records:
            obj_res = _record_to_object_result(rec)
            results.append(obj_res)
            if not obj_res.skipped:
                matrix.add(obj_res)
            metrics.add_discovered(1)
            metrics.record_journal_entry(rec)
            resumed_count += 1
    elif not config.resume and journal_path.exists():
        journal_path.unlink()

    if on_start is not None:
        on_start(metrics_url)

    remaining_max: int | None = None
    if config.max_docs is not None:
        remaining_max = max(0, config.max_docs - resumed_count)

    walker = iter(
        walk_corpus(
            config.corpus_dir,
            include=config.include,
            exclude=config.exclude,
            resume_keys=resume_keys if config.resume else None,
            max_docs=remaining_max,
        )
    )

    sniffed_per_ext: dict[str, int] = {}
    max_in_flight = config.max_in_flight
    interrupted = threading.Event()

    prev_sigint = prev_sigterm = None
    in_main_thread = threading.current_thread() is threading.main_thread()
    if in_main_thread:
        def _handle_signal(signum: int, _frame: Any) -> None:
            interrupted.set()
            notes.append(f"run interrupted by signal {signum}")

        prev_sigint = signal.signal(signal.SIGINT, _handle_signal)
        prev_sigterm = signal.signal(signal.SIGTERM, _handle_signal)

    completed_since_checkpoint = 0
    walker_exhausted = remaining_max == 0

    try:
        with journal_path.open("a", encoding="utf-8") as journal_file:
            with ThreadPoolExecutor(max_workers=config.workers) as pool:
                in_flight: dict[Future[tuple[JournalRecord, ObjectResult, str | None, str]], CorpusEntry] = {}

                def _top_up() -> None:
                    nonlocal walker_exhausted
                    while not walker_exhausted and not interrupted.is_set() and len(in_flight) < max_in_flight:
                        try:
                            entry = next(walker)
                        except StopIteration:
                            walker_exhausted = True
                            break
                        metrics.add_discovered(1)
                        do_sniff = (
                            sniffed_per_ext.get(entry.ext, 0) < config.sniff_per_extension
                            and entry.family != "ebcdic"
                        )
                        if do_sniff:
                            sniffed_per_ext[entry.ext] = sniffed_per_ext.get(entry.ext, 0) + 1
                        fut = pool.submit(
                            evaluate_corpus_entry,
                            config,
                            client,
                            entry,
                            do_sniff=do_sniff,
                            run_out=run_out,
                        )
                        in_flight[fut] = entry

                _top_up()
                while in_flight:
                    done, _ = wait(in_flight.keys(), return_when=FIRST_COMPLETED)
                    for fut in done:
                        in_flight.pop(fut, None)
                        if fut.cancelled():
                            continue
                        record, obj_res, note, line = fut.result()
                        journal_file.write(json.dumps(record.to_json(), separators=(",", ":"), ensure_ascii=False) + "\n")
                        journal_file.flush()

                        results.append(obj_res)
                        if not obj_res.skipped:
                            matrix.add(obj_res)
                        if note:
                            notes.append(note)
                        metrics.record_journal_entry(record)
                        log(line.replace(" ", f" [{len(results)}] ", 1))

                        completed_since_checkpoint += 1
                        if completed_since_checkpoint >= config.checkpoint_interval:
                            completed_since_checkpoint = 0
                            snap = build_corpus_report(
                                label=config.label,
                                target=config.target,
                                corpus_dir=config.corpus_dir,
                                service=service,
                                results=results,
                                matrix=matrix,
                                wall_seconds=time.monotonic() - started,
                                notes=notes,
                                exit_code=0,
                                resumed_count=resumed_count,
                                metrics_url=metrics_url,
                                manifest=manifest,
                            )
                            write_corpus_report(run_out, snap, metrics)

                    if interrupted.is_set():
                        for pending in list(in_flight.keys()):
                            pending.cancel()
                        break
                    _top_up()
    except BaseException:
        raise
    finally:
        if in_main_thread:
            if prev_sigint is not None:
                signal.signal(signal.SIGINT, prev_sigint)
            if prev_sigterm is not None:
                signal.signal(signal.SIGTERM, prev_sigterm)

    return resumed_count
