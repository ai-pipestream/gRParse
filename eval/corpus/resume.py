"""Reads an earlier run's results.jsonl back, so that a run can go on from it."""

from __future__ import annotations

import json
from pathlib import Path

from s3.battery import ObjectResult
from s3.run import log

from .journal import JournalError, JournalRecord


def load_resume_journal(journal_path: Path) -> tuple[set[tuple[str, int]], list[JournalRecord]]:
    """Read existing results.jsonl in O(N), returning ((relpath, size_bytes) set, records).

    Only the final line may be cut short (the runner was killed mid-write);
    it is dropped and the document runs again. Any other malformed line is a
    JournalError."""
    keys: set[tuple[str, int]] = set()
    records: list[JournalRecord] = []
    if not journal_path.is_file():
        return keys, records
    lines = [
        (line_no, raw_line.strip())
        for line_no, raw_line in enumerate(journal_path.read_text(encoding="utf-8").splitlines(), start=1)
        if raw_line.strip()
    ]
    for index, (line_no, line) in enumerate(lines):
        where = f"{journal_path}:{line_no}"
        try:
            data = json.loads(line)
        except json.JSONDecodeError as error:
            if index == len(lines) - 1:
                log(f"{where}: dropping a cut-short final line; that document runs again")
                continue
            raise JournalError(f"{where}: invalid JSON: {error}") from error
        record = JournalRecord.from_json(data, where)
        keys.add((record.relpath, record.size_bytes))
        records.append(record)
    return keys, records


def _record_to_object_result(record: JournalRecord) -> ObjectResult:
    return ObjectResult(
        key=record.relpath,
        extension=record.ext,
        family=record.family,
        size=record.size_bytes,
        parser_type=record.parser_type,
        collectors=list(record.collectors),
        status=record.raw_status,
        elapsed_ms=record.elapsed_ms,
        counts=dict(record.counts),
        checks=dict(record.checks),
        failures=list(record.failures),
        skipped=record.skipped,
    )
