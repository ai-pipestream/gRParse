"""One normalisation and token metric for every formula source (truth, reference, candidate, text layer).

normalise(latex) strips what does not change the formula: delimiters and display environments,
\\label/\\tag/\\nonumber/\\notag, alignment & and \\\\ line breaks, spacing commands, \\left/\\right and
sizing commands, \\displaystyle; maps \\text/\\mathrm/\\operatorname/\\textrm/\\mathit/\\rm{...} to their
argument; maps a few synonyms to one spelling; drops {} around a single token.
tokens(latex) splits normalised LaTeX into commands (\\alpha), single characters, and digits one by one.
distance(a, b) is token Levenshtein over max(len) of the two token lists: 0 identical, 1 nothing shared.
"""
from __future__ import annotations

import re

ENVS = r"(?:equation|align|gather|multline|eqnarray|split|aligned|gathered|alignat|flalign)\*?"
SPACING = r"\\(?:quad|qquad|,|;|:|!|\s|enspace|thinspace|medspace|thickspace|hfill|hspace\*?\{[^}]*\}|vspace\*?\{[^}]*\})"
SIZING = r"\\(?:left|right|big|Big|bigg|Bigg|bigl|bigr|Bigl|Bigr|biggl|biggr|Biggl|Biggr|middle)(?![a-zA-Z])"
WRAPPERS = ("text", "mathrm", "operatorname", "textrm", "mathit", "textit", "rm", "mbox", "textnormal",
            "operatorname*", "mathnormal")
SYNONYMS = {r"\le": r"\leq", r"\ge": r"\geq", r"\ne": r"\neq", r"\to": r"\rightarrow", r"\gets": r"\leftarrow",
            r"\lvert": "|", r"\rvert": "|", r"\vert": "|", r"\lVert": r"\|", r"\rVert": r"\|", r"\Vert": r"\|",
            r"\lbrace": r"\{", r"\rbrace": r"\}", r"\dfrac": r"\frac", r"\tfrac": r"\frac", r"\varepsilon": r"\epsilon",
            r"\top": "T", r"\intercal": "T", r"\cdotp": r"\cdot", r"\ldots": r"\dots", r"\cdots": r"\dots", r"\ast": "*"}
TOKEN = re.compile(r"\\[a-zA-Z]+\*?|\\.|[^\s]")


def _unwrap(s: str) -> str:
    # \text{abc} -> abc, matching nested braces one level deep.
    pattern = re.compile(r"\\(" + "|".join(re.escape(w) for w in WRAPPERS) + r")\s*\{((?:[^{}]|\{[^{}]*\})*)\}")
    previous = None
    while previous != s:
        previous, s = s, pattern.sub(lambda m: m.group(2), s)
    return s


def normalise(latex: str) -> str:
    s = latex or ""
    s = re.sub(r"(?<!\\)%.*", "", s)  # comments
    s = re.sub(r"\\begin\{" + ENVS + r"\}(\{[^}]*\})?|\\end\{" + ENVS + r"\}", " ", s)
    s = re.sub(r"\$\$|\\\[|\\\]|\\\(|\\\)|(?<!\\)\$", " ", s)
    s = re.sub(r"\\(?:label|tag\*?|eqref|ref)\s*\{[^}]*\}|\\(?:nonumber|notag)\b", " ", s)
    # A literal equation number at the end is the same thing as \tag{n}.
    s = re.sub(r"(?:\\q?quad\s*)?\(\s*[A-Z]?\d{1,3}(?:\.\d{1,3})?[a-z]?\s*\)\s*[.,]?\s*$", " ", s.strip())
    s = re.sub(r"\\\\(\[[^\]]*\])?", " ", s)
    s = re.sub(r"(?<!\\)&", " ", s)
    s = re.sub(SPACING, " ", s)
    s = re.sub(SIZING, " ", s)
    s = re.sub(r"\\(?:displaystyle|textstyle|scriptstyle|limits|nolimits)(?![a-zA-Z])", " ", s)
    s = _unwrap(s)
    s = re.sub(r"\\[a-zA-Z]+", lambda m: SYNONYMS.get(m.group(0), m.group(0)), s)
    previous = None
    while previous != s:  # {x} -> x for a single token
        previous, s = s, re.sub(r"\{\s*(\\[a-zA-Z]+|[^\s{}\\])\s*\}", r" \1 ", s)
    s = s.replace("{}", " ")
    return " ".join(TOKEN.findall(s))


def tokens(latex: str) -> list[str]:
    return normalise(latex).split()


def distance(a: list[str], b: list[str]) -> float:
    if not a and not b:
        return 0.0
    previous = list(range(len(b) + 1))
    for i, ta in enumerate(a, 1):
        current = [i]
        for j, tb in enumerate(b, 1):
            current.append(min(previous[j] + 1, current[j - 1] + 1, previous[j - 1] + (ta != tb)))
        previous = current
    return previous[-1] / max(len(a), len(b))


def score(truth: str, guess: str) -> tuple[float, bool]:
    a, b = tokens(truth), tokens(guess)
    return distance(a, b), bool(a) and a == b


def math_from_reply(reply: str) -> str:
    """The LaTeX in a VLM reply: a bare reply as is; prose with math blocks, the longest display block."""
    text = re.sub(r"```(?:latex|tex)?", "", reply or "")
    text = re.sub(r"\\documentclass.*?\\begin\{document\}|\\end\{document\}|\\usepackage(\[[^\]]*\])?\{[^}]*\}",
                  " ", text, flags=re.S)
    blocks = [b for g in re.findall(r"\\\[(.*?)\\\]|\$\$(.*?)\$\$|\\begin\{(?:equation|align|gather)\*?\}(.*?)"
                                    r"\\end\{(?:equation|align|gather)\*?\}", text, flags=re.S) for b in g if b]
    if blocks:
        return max(blocks, key=len)
    inline = [b for g in re.findall(r"\\\((.*?)\\\)|(?<!\\)\$(.+?)(?<!\\)\$", text, flags=re.S) for b in g if b]
    if inline and re.match(r"\s*(The|This|It|Here|In|To)\b", text):
        return max(inline, key=len)
    return text.strip()
