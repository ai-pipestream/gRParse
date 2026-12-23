"""Finds the documents of a corpus directory, one at a time, without listing the
tree first."""

from __future__ import annotations

import fnmatch
import os
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

from s3.formats import extension_of, family_of
from s3.run import LAYOUT_SUFFIX

SKIPPED_DIRS: frozenset[str] = frozenset({
    ".git",
    "node_modules",
    "__pycache__",
    ".venv",
    "venv",
    ".tox",
    ".mypy_cache",
    ".pytest_cache",
    ".ruff_cache",
})
SKIPPED_FILES: frozenset[str] = frozenset({
    ".DS_Store",
    "Thumbs.db",
})


@dataclass(frozen=True)
class CorpusEntry:
    """One discovered file yielded lazily by walk_corpus."""

    path: Path
    relpath: str
    size_bytes: int
    ext: str
    family: str
    layout_path: Path | None = None


def _matches_any(relpath: str, name: str, patterns: tuple[str, ...]) -> bool:
    return any(fnmatch.fnmatch(relpath, pat) or fnmatch.fnmatch(name, pat) for pat in patterns)


def companion_layout_path(entry_path: Path) -> Path | None:
    """Check in O(1) directly on disk whether <stem>.layout.json sits beside an .ebc file."""
    candidate = entry_path.with_suffix(LAYOUT_SUFFIX)
    return candidate if candidate.is_file() else None


def walk_corpus(
    corpus_dir: Path,
    *,
    include: tuple[str, ...] = (),
    exclude: tuple[str, ...] = (),
    resume_keys: set[tuple[str, int]] | None = None,
    max_docs: int | None = None,
) -> Iterator[CorpusEntry]:
    """Stream files lazily from ``corpus_dir`` using recursive ``os.scandir``.

    Yields the first matching document immediately without pre-listing or
    sorting the full tree. Skips hidden files and directories, ``.git``,
    ``node_modules``, ``__pycache__``, ``.DS_Store``, and ``*.layout.json``
    companion files. Resolves ``.ebc`` companion layouts in O(1) via
    ``Path(entry.path).with_suffix(".layout.json").is_file()``.
    """
    root = corpus_dir.resolve()
    yielded = 0

    def _scan_dir(current: Path, rel_prefix: str) -> Iterator[CorpusEntry]:
        nonlocal yielded
        try:
            scanner = os.scandir(current)
        except OSError:
            return
        with scanner as it:
            for entry in it:
                if max_docs is not None and yielded >= max_docs:
                    return
                name = entry.name
                if name.startswith(".") or name in SKIPPED_FILES:
                    continue
                try:
                    is_dir = entry.is_dir(follow_symlinks=False)
                except OSError:
                    continue
                if is_dir:
                    if name in SKIPPED_DIRS:
                        continue
                    sub_prefix = f"{rel_prefix}/{name}" if rel_prefix else name
                    yield from _scan_dir(Path(entry.path), sub_prefix)
                    continue
                try:
                    if not entry.is_file(follow_symlinks=False):
                        continue
                    size_bytes = entry.stat(follow_symlinks=False).st_size
                except OSError:
                    continue
                if name.lower().endswith(LAYOUT_SUFFIX):
                    continue
                relpath = f"{rel_prefix}/{name}" if rel_prefix else name
                if include and not _matches_any(relpath, name, include):
                    continue
                if exclude and _matches_any(relpath, name, exclude):
                    continue
                if resume_keys is not None and (relpath, size_bytes) in resume_keys:
                    continue
                entry_path = Path(entry.path)
                ext = extension_of(name)
                family = family_of(ext)
                layout_path = companion_layout_path(entry_path) if family == "ebcdic" else None
                yielded += 1
                yield CorpusEntry(
                    path=entry_path,
                    relpath=relpath,
                    size_bytes=size_bytes,
                    ext=ext,
                    family=family,
                    layout_path=layout_path,
                )

    yield from _scan_dir(root, "")
