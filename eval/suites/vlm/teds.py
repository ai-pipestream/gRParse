"""TEDS (tree edit distance similarity, Zhong et al. 2020) for table cells, stdlib only.

A table becomes an HTML-shaped tree: ``table`` > ``tr`` per row > ``td`` per
cell carrying its colspan, rowspan and normalised text. The edit distance is
the exact tree edit distance (Zhang and Shasha) with insert and delete cost
1 and a rename cost of 1 when tag or spans differ, else, for ``td`` and
unless only structure is scored, the normalised Levenshtein distance of the
two texts. TEDS = 1 - distance / size of the larger tree.
"""

from __future__ import annotations

import re
import unicodedata
from dataclasses import dataclass, field
from typing import Any


@dataclass
class Node:
    tag: str
    colspan: int = 1
    rowspan: int = 1
    content: str = ""
    children: list[Node] = field(default_factory=list)

    def size(self) -> int:
        return 1 + sum(c.size() for c in self.children)


def norm_text(text: str) -> str:
    s = unicodedata.normalize("NFKC", text or "")
    s = re.sub(r"<[^>]+>", "", s)  # inline markup a mapper may keep
    s = re.sub(r"[*_`$\\]", "", s)  # markdown and LaTeX emphasis residue
    return re.sub(r"\s+", " ", s).strip().lower()


def levenshtein(a: str, b: str) -> int:
    if len(a) < len(b):
        a, b = b, a
    previous = list(range(len(b) + 1))
    for i, ca in enumerate(a, 1):
        current = [i]
        for j, cb in enumerate(b, 1):
            current.append(min(previous[j] + 1, current[j - 1] + 1, previous[j - 1] + (ca != cb)))
        previous = current
    return previous[-1]


def normalized_distance(a: str, b: str) -> float:
    longest = max(len(a), len(b))
    return levenshtein(a, b) / longest if longest else 0.0


def cells_of(data: dict[str, Any]) -> list[dict[str, Any]]:
    """Cells from Docling-dialect JSON or proto JSON (camelCase) table data."""
    out = []
    for c in data.get("table_cells") or data.get("tableCells") or []:
        def get(snake: str, camel: str, default: int = 0, cell: dict[str, Any] = c) -> int:
            return int(cell.get(snake, cell.get(camel, default)))
        out.append({"r0": get("start_row_offset_idx", "startRowOffsetIdx"),
                    "r1": get("end_row_offset_idx", "endRowOffsetIdx", 1),
                    "c0": get("start_col_offset_idx", "startColOffsetIdx"),
                    "c1": get("end_col_offset_idx", "endColOffsetIdx", 1),
                    "text": c.get("text", "")})
    return out


def tree_of(data: dict[str, Any]) -> Node:
    rows: dict[int, list[dict[str, Any]]] = {}
    for cell in cells_of(data):
        rows.setdefault(cell["r0"], []).append(cell)
    root = Node("table")
    for r in sorted(rows):
        tr = Node("tr")
        for c in sorted(rows[r], key=lambda x: x["c0"]):
            tr.children.append(Node("td", max(1, c["c1"] - c["c0"]), max(1, c["r1"] - c["r0"]), norm_text(c["text"])))
        root.children.append(tr)
    return root


def rename_cost(a: Node, b: Node, structure_only: bool) -> float:
    if a.tag != b.tag or a.colspan != b.colspan or a.rowspan != b.rowspan:
        return 1.0
    if a.tag == "td" and not structure_only:
        return normalized_distance(a.content, b.content)
    return 0.0


def postorder(root: Node) -> tuple[list[Node], list[int]]:
    """Nodes in post-order and, per node, the index of its leftmost leaf."""
    nodes: list[Node] = []
    leftmost: list[int] = []

    def visit(node: Node) -> int:
        first = None
        for child in node.children:
            leaf = visit(child)
            first = leaf if first is None else first
        nodes.append(node)
        leftmost.append(len(nodes) - 1 if first is None else first)
        return leftmost[-1]

    visit(root)
    return nodes, leftmost


def keyroots(leftmost: list[int]) -> list[int]:
    seen: dict[int, int] = {}
    for i, leaf in enumerate(leftmost):
        seen[leaf] = i  # the highest node with this leftmost leaf
    return sorted(seen.values())


def tree_distance(a: Node, b: Node, structure_only: bool = False) -> float:
    """Zhang-Shasha tree edit distance with unit insert and delete."""
    na, la = postorder(a)
    nb, lb = postorder(b)
    td = [[0.0] * len(nb) for _ in na]
    for i in keyroots(la):
        for j in keyroots(lb):
            li, lj = la[i], lb[j]
            rows, cols = i - li + 2, j - lj + 2
            fd = [[0.0] * cols for _ in range(rows)]
            for x in range(1, rows):
                fd[x][0] = fd[x - 1][0] + 1
            for y in range(1, cols):
                fd[0][y] = fd[0][y - 1] + 1
            for x in range(1, rows):
                for y in range(1, cols):
                    ia, jb = li + x - 1, lj + y - 1
                    delete, insert = fd[x - 1][y] + 1, fd[x][y - 1] + 1
                    if la[ia] == li and lb[jb] == lj:
                        fd[x][y] = min(delete, insert, fd[x - 1][y - 1] + rename_cost(na[ia], nb[jb], structure_only))
                        td[ia][jb] = fd[x][y]
                    else:
                        fd[x][y] = min(delete, insert, fd[la[ia] - li][lb[jb] - lj] + td[ia][jb])
    return td[-1][-1]


def teds(pred: dict[str, Any], truth: dict[str, Any], structure_only: bool = False) -> float:
    tp, tt = tree_of(pred), tree_of(truth)
    n = max(tp.size(), tt.size())
    if n <= 1:
        return 1.0 if tp.size() == tt.size() else 0.0
    return 1.0 - tree_distance(tp, tt, structure_only) / n
