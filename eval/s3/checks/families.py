"""What one family of files promises: slides, the pictures of a word-processing
document, the headings of a page, the parts of a mail, the spine of a book."""

from __future__ import annotations

from scorecard.summary import normalize_text

from .registry import SNIPPET, Failure, ObjectContext, _cap, _fail, check, has_view, snippet


@check("slides", "presentations: at least one SLIDE group, one group per source slide, groups in page order, "
                 "and the deck title exactly once, on the first slide",
       applies=lambda ctx: has_view(ctx) and ctx.family == "deck")
def slides(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    groups = view.groups_labelled("slide")
    if not groups:
        return [_fail("slides", "no SLIDE group in the body", groups=len(view.doc.get("groups", []) or []))]
    failures = []
    if ctx.facts.slides is not None and ctx.facts.slides != len(groups):
        failures.append(_fail("slides", "slide group count differs from the source",
                              groups=len(groups), source=ctx.facts.slides))
    last_page = 0
    for group in groups:
        page = view.first_page_under(group)
        if not page:
            continue
        if page < last_page:
            failures.append(_fail("slides", "slide groups out of page order", group=group.ref,
                                  page=page, previous=last_page))
            break
        last_page = max(last_page, page)
    titles = view.titles()
    if len(titles) > 1:
        failures.append(_fail("slides", "deck title emitted more than once",
                              titles=_cap([snippet(view.text(t)) for t in titles])))
    elif titles and view.parent_ref(titles[0]) != groups[0].ref:
        failures.append(_fail("slides", "deck title is not on the first slide", parent=view.parent_ref(titles[0]),
                              first_slide=groups[0].ref))
    return failures


@check("docx_pictures", "word-processing documents: every placed picture sits on a page, follows an item on the "
                        "same or an earlier page, pictures come in page order, and a docx yields at least as "
                        "many pictures as it has inline drawings",
       applies=lambda ctx: has_view(ctx) and ctx.family == "word")
def docx_pictures(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    failures = []
    nodes = view.body.nodes
    pictures = [(index, node) for index, node in enumerate(nodes) if node.kind == "picture"]
    if ctx.facts.inline_pictures is not None and len(pictures) < ctx.facts.inline_pictures:
        failures.append(_fail("docx_pictures", "fewer pictures than the source's inline drawings",
                              pictures=len(pictures), source=ctx.facts.inline_pictures))
    last_page = 0
    for index, picture in pictures:
        page = view.first_page(picture)
        if page < 1:
            failures.append(_fail("docx_pictures", "picture without a page", ref=picture.ref))
            continue
        if page < last_page:
            failures.append(_fail("docx_pictures", "pictures out of page order", ref=picture.ref, page=page,
                                  previous=last_page))
        last_page = max(last_page, page)
        # Footnotes sit where their notes stream, not in the text flow, as
        # reading_order also treats them.
        anchor = next((nodes[i] for i in range(index - 1, -1, -1)
                       if nodes[i].kind != "picture" and view.label(nodes[i]) != "footnote"), None)
        if anchor is not None:
            anchor_page = view.first_page(anchor)
            if anchor_page > page:
                failures.append(_fail("docx_pictures", "picture anchored after an item on a later page",
                                      ref=picture.ref, page=page, anchor=anchor.ref, anchor_page=anchor_page))
    return failures


def _norm(text: str) -> str:
    return normalize_text(text).lower()


@check("headings", "html and markdown: at most one shown title, a first-level heading or the front-matter title; an "
                   "html <title> is the one furniture title; every source heading appears in order with its level, a "
                   "first-level heading allowed to be the title",
       applies=lambda ctx: has_view(ctx) and ctx.family in ("html", "markdown"))
def headings(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    failures = []
    source = ctx.facts.headings
    shown, named = view.shown_titles(), [t for t in view.titles() if view.content_layer(t) == "furniture"]
    if len(shown) > 1:
        failures.append(_fail("headings", "more than one title item", titles=_cap([snippet(view.text(t)) for t in shown])))
    if ctx.facts.title is not None or source is not None:
        declared = {_norm(ctx.facts.title or "")} - {""}
        # Only an html <title> names the page without being shown.
        hidden = declared if ctx.family == "html" else set()
        if sorted(_norm(view.text(t)) for t in named) != sorted(hidden):
            failures.append(_fail("headings", "the furniture title items are not the html <title> once",
                                  titles=_cap([snippet(view.text(t)) for t in named]), source_title=ctx.facts.title))
        first = {_norm(text) for level, text in source or () if level == 1} | (declared - hidden)
        for title in (t for t in shown if _norm(view.text(t)) not in first):
            failures.append(_fail("headings", "title item is neither the source title nor a first-level heading",
                                  title=snippet(view.text(title)), source_title=ctx.facts.title))
        if first and not shown and not named:
            failures.append(_fail("headings", "source declares a title but no title item was emitted", candidates=_cap(sorted(first))))
    if source is None:
        return failures
    heads = view.headings()
    pointer = 0
    missing, wrong = [], []
    for level, text in source:
        key = _norm(text)
        if not key:
            continue
        found = next((i for i in range(pointer, len(heads)) if _norm(view.text(heads[i])) == key), None)
        if found is None:
            missing.append(f"h{level} {text[:SNIPPET]!r}")
            continue
        node = heads[found]
        if node.text_kind == "title":
            if level != 1:
                wrong.append(f"h{level} {text[:40]!r} became the title")
        elif view.level(node) != level:
            wrong.append(f"h{level} {text[:40]!r} -> level {view.level(node)}")
        pointer = found + 1
    if missing:
        failures.append(_fail("headings", "source heading missing or out of order", headings=_cap(missing),
                              document=_cap([f"{view.level(h)} {snippet(view.text(h))!r}" for h in heads])))
    if wrong:
        failures.append(_fail("headings", "heading level differs from the source", headings=_cap(wrong)))
    return failures


@check("email_shape", "mail: a typed EmailMeta with a sender, the subject as source_meta.title or the title "
                      "item, a non-empty body, and one attachments entry per attachment part with a name, a "
                      "media type and an item_ref that resolves",
       applies=lambda ctx: has_view(ctx) and ctx.family == "email")
def email_shape(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    doc = view.doc
    failures = []
    meta = doc.get("email")
    if not isinstance(meta, dict) or not meta.get("from"):
        failures.append(_fail("email_shape", "no typed EmailMeta with a sender", email=bool(meta)))
    subject = (doc.get("source_meta") or {}).get("title") or (view.text(view.titles()[0]) if view.titles() else "")
    if not subject:
        failures.append(_fail("email_shape", "no subject (source_meta.title or title item)"))
    if not any(node.kind == "text" and node.text_kind != "title" and view.text(node) for node in view.body.nodes):
        failures.append(_fail("email_shape", "no body text"))
    entries = doc.get("attachments", []) or []
    # kind "body" registers a message body the mail fold did not map (an HTML
    # alternative, say) so a reader knows it was left out. It is not an
    # attachment and the message gave it no name, so it needs only its media
    # type.
    attachments = [entry for entry in entries if entry.get("kind") != "body"]
    bodies = [entry for entry in entries if entry.get("kind") == "body"]
    if ctx.facts.attachments and len(attachments) < ctx.facts.attachments:
        failures.append(_fail("email_shape", "fewer attachments entries than attachment parts",
                              attachments=len(attachments), source=ctx.facts.attachments))
    bad = []
    for entry in attachments:
        if not entry.get("name") or not entry.get("media_type"):
            bad.append(f"{entry.get('id', '')}: name={entry.get('name', '')!r} media_type={entry.get('media_type', '')!r}")
        elif entry.get("item_ref") and entry["item_ref"] not in view.arena:
            bad.append(f"{entry.get('id', '')}: item_ref {entry['item_ref']} does not resolve")
    bad += [f"{entry.get('id', '')}: body entry without a media type" for entry in bodies
            if not entry.get("media_type")]
    if bad:
        failures.append(_fail("email_shape", "attachment entry without name, media type or a resolving item_ref",
                              entries=_cap(bad)))
    return failures


@check("epub_spine", "books: one CHAPTER group per XHTML spine item, in spine order, each with content unless "
                     "its spine item shows nothing",
       applies=lambda ctx: has_view(ctx) and ctx.family == "epub")
def epub_spine(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    groups = view.groups_labelled("chapter")
    if not groups:
        return [_fail("epub_spine", "no CHAPTER group in the body", groups=len(view.doc.get("groups", []) or []))]
    failures = []
    if ctx.facts.spine is not None:
        xhtml = [href for href, media in ctx.facts.spine
                 if media in ("application/xhtml+xml", "text/html") or href.lower().endswith((".xhtml", ".html", ".htm"))]
        names = [group.item.get("name", "") or "" for group in groups]
        if len(groups) != len(xhtml):
            failures.append(_fail("epub_spine", "chapter group count differs from the spine",
                                  groups=len(groups), spine=len(xhtml), names=_cap(names)))
        elif all(names):
            in_order = all(name.endswith(href.rsplit("/", 1)[-1]) or href.endswith(name)
                           for name, href in zip(names, xhtml))
            if not in_order:
                failures.append(_fail("epub_spine", "chapter groups are not in spine order", names=_cap(names),
                                      spine=_cap(xhtml)))
    # A chapter whose spine item has nothing to show stays empty, truthfully.
    blank = ctx.facts.extra.get("empty_spine") or []
    empty = [f"{group.ref} {group.item.get('name', '')!r}" for group in groups if not view.children_refs(group)
             and not any((group.item.get("name") or "").endswith(href) or href.endswith(group.item.get("name") or "\0")
                         for href in blank)]
    if empty:
        failures.append(_fail("epub_spine", "chapter group without content", groups=_cap(empty)))
    return failures
