"""Reads an earlier run's results.jsonl back, so that a run can go on from it."""

from __future__ import annotations

import json
import os
from pathlib import Path

from s3.battery import ObjectResult
from s3.run import log

from .journal import JournalError, JournalRecord


def load_resume_journal(journal_path: Path) -> tuple[set[tuple[str, int]], list[JournalRecord]]:
    """Read existing results.jsonl in O(N), returning ((relpath, size_bytes) set, records).

    Afterwards the file ends with a whole line, ready for the next record.
    Only the final line may be cut short (the runner was killed mid-write):
    it is taken out of the file, where the next record would be glued to it,
    and the document runs again. Any other malformed line is a JournalError,
    which leaves the file as it is."""
    if not journal_path.is_file():
        return set(), []
    content = journal_path.read_bytes()
    lines: list[tuple[int, int, bytes]] = []
    offset = 0
    # Not splitlines(): a name may hold a character that it takes for a line end.
    for line_no, line in enumerate(content.split(b"\n"), start=1):
        if line.strip():
            lines.append((line_no, offset, line))
        offset += len(line) + 1
    records: list[JournalRecord] = []
    whole = len(content)
    for index, (line_no, offset, line) in enumerate(lines):
        where = f"{journal_path}:{line_no}"
        try:
            data = json.loads(line.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as error:
            if index == len(lines) - 1:
                log(f"{where}: dropping a cut-short final line; that document runs again")
                whole = offset
                break
            raise JournalError(f"{where}: invalid JSON: {error}") from error
        records.append(JournalRecord.from_json(data, where))
    if whole < len(content):
        os.truncate(journal_path, whole)
    elif lines and not content.endswith(b"\n"):
        with journal_path.open("ab") as journal:
            journal.write(b"\n")
    return {(record.relpath, record.size_bytes) for record in records}, records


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
