"""Word-level text scores between a candidate document and its reference.

- word agreement, both directions, per page: the reference's words the
  candidate also has on that page (recall) and the candidate's words the
  reference also has (precision), as multisets. Every text item counts (body,
  furniture, figure text, captions, footnotes, formulas) and every table cell.
  What an export places on no page is held together as page 0, so leaving a
  place out does not take the words out of the count.
- leaked words: words of candidate text items (captions excluded) whose box
  centre lies inside one of the candidate's own table boxes on the same page,
  i.e. table content emitted a second time, or instead, as body text.
- paragraph word order: for paragraph pairs matched one to one by box (IoU
  0.5, same label), how much of the word sequence lines up in order
  (difflib matching blocks over the longer side); pairs holding the same
  words in a different order are counted separately.

Typography is folded (typography.words) only for these comparisons.
"""

from __future__ import annotations

import sys
from collections import Counter, defaultdict
from collections.abc import Iterator
from difflib import SequenceMatcher
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites.geometry import Box, centre_in, first_page_box, item_boxes, match_one_to_one, union  # noqa: E402
from suites.typography import words  # noqa: E402

PARAGRAPH_LABELS = frozenset({"text", "list_item", "caption", "footnote", "section_header", "title"})
LOST_EXAMPLES = 30


def parent_ref(item: dict[str, Any]) -> str:
    return str((item.get("parent") or {}).get("$ref") or "")


def read_places(text: str, provs: list[dict[str, Any]]) -> tuple[list[tuple[int, int, int]], int | None]:
    """The (start, end, page) of each place whose charspan has characters of the text in it, and the page of
    the first place that states none. A later page's charspans that restart at 0 are shifted past the earlier
    part."""
    spans: list[tuple[int, int, int]] = []
    silent: list[int] = []
    offset, last_page, high = 0, None, 0
    for prov in provs:
        page, charspan = int(prov.get("page_no") or 0), prov.get("charspan")
        start, end = charspan if isinstance(charspan, list) and len(charspan) == 2 else (0, 0)
        shift = high + 1 if last_page not in (None, page) and start + offset < high else offset
        start, end = start + shift, end + shift
        if max(start, 0) >= min(end, len(text)):
            silent.append(page)
            continue
        offset, last_page, high = shift, page, max(high, end)
        spans.append((start, end, page))
    return spans, silent[0] if silent else None


def fit(text: str, spans: list[tuple[int, int, int]]) -> tuple[int, bool]:
    """How well charspans fit a text: how many of their ends stand inside no word of it, and whether they
    reach its end."""
    def between_words(at: int) -> bool:
        return at in (0, len(text)) or (0 < at < len(text) and (text[at - 1].isspace() or text[at].isspace()))

    ends = [at for start, end, _ in spans for at in (start, end)]
    return sum(map(between_words, ends)), max(ends, default=0) == len(text)


def counted_text(orig: str, text: str, provs: list[dict[str, Any]]) -> str:
    """The one of `orig` and `text` that an item's charspans count the characters of: `orig`, as a list item's
    do, or `text` where that was repaired and they were moved along."""
    if orig == text:
        return orig
    spans, _ = read_places(text, provs)
    # Two lines have a blank between them until a repair joins the word that was parted there.
    if {start for start, _, _ in spans} & {end for _, end, _ in spans}:
        return text
    return max((orig, text), key=lambda found: fit(found, read_places(found, provs)[0]))


def item_pages(doc: dict[str, Any], item: dict[str, Any]) -> dict[int, str]:
    """An item's words per page, each of them once. An item on one page stands there whole, and one without a
    place on no page (0). Over several pages a word stands on the page of the charspan that has it, or a part
    of it, and is parted only where two pages have parts of it. A word that no charspan has stands at the
    first place that states no characters, or else with the word after it."""
    provs = item.get("prov") or []
    orig = item.get("orig") or item.get("text") or ""
    text = item.get("text") or orig
    pages = [int(prov.get("page_no") or 0) for prov in provs]
    if len(set(pages)) < 2:
        return {next(iter(pages), 0): text}
    counted = counted_text(orig, text, provs)
    spans, silent = read_places(counted, provs)
    page_of: list[int | None] = [None] * len(counted)
    reach = 0
    for start, end, page in sorted(spans):
        start, end = max(start, reach), min(end, len(counted))
        if start < end:
            page_of[start:end] = [page] * (end - start)
            reach = end
    pieces: list[tuple[int | None, str]] = []
    at = 0
    for word in counted.split():
        at = counted.index(word, at)
        letters, at = page_of[at:at + len(word)], at + len(word)
        own = [page for page in letters if page is not None] or [silent]
        if len(set(own)) == 1:
            pieces.append((own[0], word))
            continue
        # A letter that no charspan has goes with the one after it.
        page, parts = own[-1], defaultdict(list)
        for letter, has in zip(reversed(word), reversed(letters), strict=True):
            page = page if has is None else has
            parts[page].append(letter)
        pieces.extend((page, "".join(reversed(part))) for page, part in parts.items())
    page = next((page for page, _ in reversed(pieces) if page is not None), pages[0])
    found: dict[int, list[str]] = defaultdict(list)
    for has, piece in reversed(pieces):
        page = page if has is None else has
        found[page].append(piece)
    if len(found) < 2:
        return {page: text}
    return {page: " ".join(reversed(part)) for page, part in found.items()}


def page_words(doc: dict[str, Any]) -> dict[int, Counter[str]]:
    """Every word of the document per page: text items and table cells."""
    out: dict[int, Counter[str]] = defaultdict(Counter)
    for item in doc.get("texts") or []:
        for page, text in item_pages(doc, item).items():
            out[page].update(words(text))
    for table in doc.get("tables") or []:
        page = int(next(iter(table.get("prov") or []), {}).get("page_no") or 0)
        for cell in (table.get("data") or {}).get("table_cells") or []:
            out[page].update(words(cell.get("text") or ""))
    return out


def agreement(candidate: dict[str, Any], reference: dict[str, Any]) -> dict[str, Any]:
    cand, ref = page_words(candidate), page_words(reference)
    matched = cand_total = ref_total = 0
    lost: Counter[str] = Counter()
    extra: Counter[str] = Counter()
    for page in set(cand) | set(ref):
        c, r = cand.get(page, Counter()), ref.get(page, Counter())
        matched += sum((c & r).values())
        cand_total += sum(c.values())
        ref_total += sum(r.values())
        lost.update(r - c)
        extra.update(c - r)
    return {"matched": matched, "candidate_words": cand_total, "reference_words": ref_total,
            "lost": lost, "extra": extra}


def table_boxes(doc: dict[str, Any]) -> dict[int, list[Box]]:
    out: dict[int, list[Box]] = defaultdict(list)
    for table in doc.get("tables") or []:
        located = first_page_box(doc, table)
        if located is not None:
            out[located[0]].append(located[1])
    return out


def leaked_words(doc: dict[str, Any]) -> dict[str, Any]:
    """Words of non-caption text items whose centre lies inside a table box of the same document."""
    tables = table_boxes(doc)
    items = leaked = 0
    examples: list[str] = []
    for item in doc.get("texts") or []:
        if item.get("label") == "caption" or parent_ref(item).startswith("#/tables"):
            continue
        for page, boxes in item_boxes(doc, item).items():
            if not boxes or not any(centre_in(union(boxes), t) for t in tables.get(page, [])):
                continue
            items += 1
            found = words(item_pages(doc, item).get(page, ""))
            leaked += len(found)
            if len(examples) < 5 and found:
                examples.append(f"p{page} {item.get('self_ref')} {' '.join(found[:12])}")
    return {"items": items, "words": leaked, "examples": examples}


def paragraphs(doc: dict[str, Any]) -> Iterator[tuple[int, Box, str, list[str]]]:
    for item in doc.get("texts") or []:
        label = str(item.get("label") or "")
        if label not in PARAGRAPH_LABELS:
            continue
        for page, boxes in item_boxes(doc, item).items():
            if len(boxes) == 1:  # a paragraph split over columns has no single box to match
                yield page, boxes[0], label, words(item_pages(doc, item).get(page, ""))


def word_order(candidate: dict[str, Any], reference: dict[str, Any]) -> dict[str, Any]:
    cand, ref = defaultdict(list), defaultdict(list)
    for page, box, label, ws in paragraphs(candidate):
        cand[page].append((box, label, ws))
    for page, box, label, ws in paragraphs(reference):
        ref[page].append((box, label, ws))
    pairs, score_sum, reordered, exact = 0, 0.0, 0, 0
    for page in set(cand) & set(ref):
        left, right = cand[page], ref[page]
        for i, j in match_one_to_one([b for b, _, _ in left], [b for b, _, _ in right]).items():
            (_, la, a), (_, lb, b) = left[i], right[j]
            if la != lb or not a or not b:
                continue
            pairs += 1
            same = sum(block.size for block in SequenceMatcher(None, a, b, autojunk=False).get_matching_blocks())
            score = same / max(len(a), len(b))
            score_sum += score
            exact += a == b
            reordered += a != b and Counter(a) == Counter(b)
    return {"pairs": pairs, "order_sum": score_sum, "exact": exact, "same_words_reordered": reordered}


def score_documents(pairs: list[Any]) -> dict[str, Any]:
    """Totals and per-document rows over runs.DocPair items."""
    total = {"matched": 0, "candidate_words": 0, "reference_words": 0}
    lost: Counter[str] = Counter()
    extra: Counter[str] = Counter()
    leaks = {"items": 0, "words": 0}
    order = {"pairs": 0, "order_sum": 0.0, "exact": 0, "same_words_reordered": 0}
    rows = []
    for pair in pairs:
        agree = agreement(pair.candidate, pair.reference)
        leak = leaked_words(pair.candidate)
        ordered = word_order(pair.candidate, pair.reference)
        for key in total:
            total[key] += agree[key]
        lost.update(agree["lost"])
        extra.update(agree["extra"])
        leaks["items"] += leak["items"]
        leaks["words"] += leak["words"]
        for key in order:
            order[key] += ordered[key]
        rows.append({"doc": pair.key, **{k: agree[k] for k in total},
                     "recall": ratio(agree["matched"], agree["reference_words"]),
                     "precision": ratio(agree["matched"], agree["candidate_words"]),
                     "leaked_words": leak["words"], "leak_examples": leak["examples"],
                     "paragraph_pairs": ordered["pairs"],
                     "paragraph_order": ratio(ordered["order_sum"], ordered["pairs"])})
    summary = {
        "documents": len(rows), **total,
        "reference_words_in_candidate": ratio(total["matched"], total["reference_words"]),
        "candidate_words_in_reference": ratio(total["matched"], total["candidate_words"]),
        "leaked_items": leaks["items"], "leaked_words": leaks["words"],
        "leaked_share": ratio(leaks["words"], total["candidate_words"]),
        "paragraph_pairs": order["pairs"], "paragraph_order": ratio(order["order_sum"], order["pairs"]),
        "paragraphs_exact": order["exact"], "paragraphs_same_words_reordered": order["same_words_reordered"],
        "most_lost": [[w, n] for w, n in lost.most_common(LOST_EXAMPLES)],
        "most_extra": [[w, n] for w, n in extra.most_common(LOST_EXAMPLES)],
    }
    return {"summary": summary, "documents": rows}


def ratio(part: float, whole: float) -> float | None:
    return round(part / whole, 4) if whole else None
