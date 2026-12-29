#!/usr/bin/env python3
"""Run buf breaking and fail on any finding that is not an accepted break.

    python3 scripts/buf-breaking-gate.py <buf> <head-dir> <base-dir>
    python3 scripts/buf-breaking-gate.py --self-test

The proto-contract CI job (#246) gates pull requests to main on buf breaking
(FILE category, see scripts/stage-protos.py). buf has no per-field ignore
for breaking rules; ignore_only in buf.yaml would exempt a rule for a whole
file. This wrapper keeps the FILE gate for everything and lets through only
the exact findings listed in ACCEPTED: same rule, same staged path, same
message (which names the field number, field name and message). Each entry
records the issue where the break was decided. An entry matches nothing once
the base already has the change, so it never hides a later regression of the
same field.
"""

import json
import os
import subprocess
import sys

ACCEPTED = [
    # Schema 1.13.0 (docling-core #1125): TrackSource times become optional so
    # an untimed cue stays unset instead of 0. Same tags and wire type (WIRE
    # and WIRE_JSON pass). Accepted by Kristian Rickert on 2026-12-07 (#551):
    # a proto3 writer without presence omits a 0 start, which a presence
    # reader sees as unset.
    {
        "type": "FIELD_SAME_CARDINALITY",
        "path": "ai/pipestream/document/v1/document.proto",
        "message": 'Field "1" with name "start_time" on message "TrackSource" changed cardinality '
        'from "optional with implicit presence" to "optional with explicit presence".',
        "issue": "#551",
    },
    {
        "type": "FIELD_SAME_CARDINALITY",
        "path": "ai/pipestream/document/v1/document.proto",
        "message": 'Field "2" with name "end_time" on message "TrackSource" changed cardinality '
        'from "optional with implicit presence" to "optional with explicit presence".',
        "issue": "#551",
    },
    # grpc-epub MediaOverlayCue.start_time (field 3) and end_time (field 4)
    # became optional so an overlay with no readable clipBegin/clipEnd stays
    # unset instead of 0. Same tags and wire type (WIRE and WIRE_JSON pass).
    # Vendored in #684. FILE breaking reports FIELD_SAME_CARDINALITY; the
    # change is wire-compatible and keeps explicit presence.
    {
        "type": "FIELD_SAME_CARDINALITY",
        "path": "ai/pipestream/epub/v1/types.proto",
        "message": 'Field "3" with name "start_time" on message "MediaOverlayCue" changed cardinality '
        'from "optional with implicit presence" to "optional with explicit presence".',
        "issue": "#684",
    },
    {
        "type": "FIELD_SAME_CARDINALITY",
        "path": "ai/pipestream/epub/v1/types.proto",
        "message": 'Field "4" with name "end_time" on message "MediaOverlayCue" changed cardinality '
        'from "optional with implicit presence" to "optional with explicit presence".',
        "issue": "#684",
    },
]


def relative_path(path: str, head: str) -> str:
    head = os.path.abspath(head)
    absolute = os.path.abspath(path) if os.path.isabs(path) else os.path.abspath(os.path.join(head, path))
    if absolute.startswith(head + os.sep):
        return absolute[len(head) + 1 :]
    return path


def accepted_issue(finding: dict, head: str) -> str | None:
    rel = relative_path(finding.get("path", ""), head)
    for entry in ACCEPTED:
        if (
            finding.get("type") == entry["type"]
            and rel == entry["path"]
            and finding.get("message") == entry["message"]
        ):
            return entry["issue"]
    return None


def judge(lines: list[str], head: str) -> tuple[list[str], list[str]]:
    """Returns (accepted report lines, rejected report lines)."""
    accepted, rejected = [], []
    for raw in lines:
        raw = raw.strip()
        if not raw:
            continue
        try:
            finding = json.loads(raw)
        except json.JSONDecodeError:
            rejected.append(f"unparsed buf output: {raw}")
            continue
        where = f"{relative_path(finding.get('path', ''), head)}:{finding.get('start_line', '?')}"
        text = f"{where} {finding.get('type')}: {finding.get('message')}"
        issue = accepted_issue(finding, head)
        if issue is None:
            rejected.append(text)
        else:
            accepted.append(f"{text} (accepted, {issue})")
    return accepted, rejected


def self_test() -> int:
    head = "/tmp/proto-head"
    ok = json.dumps({"path": f"{head}/{ACCEPTED[0]['path']}", "start_line": 618,
                     "type": ACCEPTED[0]["type"], "message": ACCEPTED[0]["message"]})
    other_field = json.dumps({"path": f"{head}/{ACCEPTED[0]['path']}", "start_line": 10,
                              "type": "FIELD_SAME_CARDINALITY",
                              "message": ACCEPTED[0]["message"].replace("TrackSource", "OtherMessage")})
    other_rule = json.dumps({"path": f"{head}/{ACCEPTED[0]['path']}", "start_line": 618,
                             "type": "FIELD_SAME_TYPE", "message": ACCEPTED[0]["message"]})
    other_file = json.dumps({"path": f"{head}/ai/pipestream/parse/v1/parse.proto", "start_line": 1,
                             "type": ACCEPTED[0]["type"], "message": ACCEPTED[0]["message"]})
    # Pin the exemption list: TrackSource times (#551) and MediaOverlayCue
    # times. A new accepted break has to be added here on purpose.
    expected_accepted = [
        {
            "type": "FIELD_SAME_CARDINALITY",
            "path": "ai/pipestream/document/v1/document.proto",
            "message": 'Field "1" with name "start_time" on message "TrackSource" changed cardinality '
            'from "optional with implicit presence" to "optional with explicit presence".',
            "issue": "#551",
        },
        {
            "type": "FIELD_SAME_CARDINALITY",
            "path": "ai/pipestream/document/v1/document.proto",
            "message": 'Field "2" with name "end_time" on message "TrackSource" changed cardinality '
            'from "optional with implicit presence" to "optional with explicit presence".',
            "issue": "#551",
        },
        {
            "type": "FIELD_SAME_CARDINALITY",
            "path": "ai/pipestream/epub/v1/types.proto",
            "message": 'Field "3" with name "start_time" on message "MediaOverlayCue" changed cardinality '
            'from "optional with implicit presence" to "optional with explicit presence".',
            "issue": "#684",
        },
        {
            "type": "FIELD_SAME_CARDINALITY",
            "path": "ai/pipestream/epub/v1/types.proto",
            "message": 'Field "4" with name "end_time" on message "MediaOverlayCue" changed cardinality '
            'from "optional with implicit presence" to "optional with explicit presence".',
            "issue": "#684",
        },
    ]
    overlay_start = json.dumps({
        "path": f"{head}/ai/pipestream/epub/v1/types.proto",
        "start_line": 498,
        "type": "FIELD_SAME_CARDINALITY",
        "message": expected_accepted[2]["message"],
    })
    overlay_end = json.dumps({
        "path": f"{head}/ai/pipestream/epub/v1/types.proto",
        "start_line": 503,
        "type": "FIELD_SAME_CARDINALITY",
        "message": expected_accepted[3]["message"],
    })
    overlay_other_field = json.dumps({
        "path": f"{head}/ai/pipestream/epub/v1/types.proto",
        "start_line": 506,
        "type": "FIELD_SAME_CARDINALITY",
        "message": 'Field "5" with name "identifier" on message "MediaOverlayCue" changed cardinality '
        'from "optional with implicit presence" to "optional with explicit presence".',
    })
    checks = [
        (judge([ok], head), (1, 0), "accepted finding passes"),
        (judge([other_field], head), (0, 1), "same rule on another message fails"),
        (judge([other_rule], head), (0, 1), "another rule on the field fails"),
        (judge([other_file], head), (0, 1), "same message in another file fails"),
        (judge(["not json"], head), (0, 1), "unparsed output fails"),
        (judge([], head), (0, 0), "no findings passes"),
        (judge([overlay_start], head), (1, 0), "MediaOverlayCue.start_time finding passes"),
        (judge([overlay_end], head), (1, 0), "MediaOverlayCue.end_time finding passes"),
        (judge([overlay_other_field], head), (0, 1),
         "same rule on another MediaOverlayCue field fails"),
    ]
    failed = 0
    for (accepted, rejected), (want_ok, want_bad), name in checks:
        if (len(accepted), len(rejected)) != (want_ok, want_bad):
            print(f"buf-breaking-gate self-test FAILED: {name}", file=sys.stderr)
            failed += 1
    if ACCEPTED != expected_accepted:
        print("buf-breaking-gate self-test FAILED: exemption list is not the expected entries",
              file=sys.stderr)
        failed += 1
    if failed:
        return 1
    print(f"buf-breaking-gate self-test: {len(checks) + 1} checks passed")
    return 0


def main() -> int:
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        return self_test()
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 64
    buf, head, base = sys.argv[1:]
    proc = subprocess.run(
        [buf, "breaking", head, "--against", base, "--error-format", "json"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode not in (0, 100):
        sys.stderr.write(proc.stdout + proc.stderr)
        print(f"buf breaking failed to run (rc {proc.returncode})", file=sys.stderr)
        return 1
    accepted, rejected = judge(proc.stdout.splitlines(), head)
    for line in accepted:
        print(line)
    for line in rejected:
        print(line, file=sys.stderr)
    if rejected:
        print(f"buf breaking: {len(rejected)} finding(s) not accepted", file=sys.stderr)
        return 1
    print(f"buf breaking: 0 findings outside the accepted list ({len(accepted)} accepted)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
