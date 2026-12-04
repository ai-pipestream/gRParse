"""Typography folding for comparisons only.

Two extractions of the same page can spell the same words with different
quotes, dashes, ligatures, soft hyphens and line-break hyphenation. The
suites fold those away before comparing words; nothing here ever rewrites a
document, and scores are always computed on the folded copy.
"""

from __future__ import annotations

import re
import unicodedata

# U+FFFE is the soft-hyphen marker some PDF text layers leave inside words.
QUOTES = str.maketrans({"‘": "'", "’": "'", "‛": "'", "′": "'", "`": "'",
                        "“": '"', "”": '"', "″": '"'})
DASHES = re.compile(r"[‐-―−]")
BULLETS = re.compile(r"[•·∙●▪]")
SPACES = re.compile(r"[  -   　]")
SOFT = re.compile(r"[­￾]")
HYPHEN_BREAK = re.compile(r"(\w)- +(\w)")
WORD = re.compile(r"[^\W_]+")

# The cumulative steps, in order, with the names a difference report shows.
STEPS = [
    ("U+FFFE soft-hyphen markers", lambda s: SOFT.sub("", s)),
    ("quotes", lambda s: s.translate(QUOTES)),
    ("dashes/minus", lambda s: DASHES.sub("-", s)),
    ("bullets", lambda s: BULLETS.sub("*", s)),
    ("ligatures/compatibility chars (NFKC)", lambda s: unicodedata.normalize("NFKC", s)),
    ("hyphenation joins", lambda s: HYPHEN_BREAK.sub(r"\1\2", s)),
    ("spacing", lambda s: re.sub(r"\s+", "", s)),
]


def collapse(text: str) -> str:
    return re.sub(r"\s+", " ", text or "").strip()


def fold(text: str) -> str:
    """Every typography step except the final space removal, then whitespace collapsed."""
    s = SPACES.sub(" ", text or "")
    for _, step in STEPS[:-1]:
        s = step(s)
    return collapse(s)


def words(text: str) -> list[str]:
    """Lower-cased runs of letters and digits after folding: the unit of every word score."""
    return [w.lower() for w in WORD.findall(fold(text))]


def cell_text(text: str) -> str:
    """A table cell's text for matching: folded words joined by one space."""
    return " ".join(words(text))
