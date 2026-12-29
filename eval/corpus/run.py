#!/usr/bin/env python3
"""Zero-stall streaming local-directory corpus runner for gRParse.

    uv run --with grpcio --with grpcio-tools python eval/corpus/run.py --corpus-dir /path/to/corpus \
        --compose-project parse-stack

Streams documents lazily via recursive os.scandir without pre-listing or
sorting the directory tree, bounds in-flight worker tasks to 2 * workers,
journals every completed document immediately to results.jsonl, writes
sharded outputs under outputs/<sha256[:2]>/<sha256>.{md,json}, and exports
live Prometheus telemetry.

Every run writes run.json beside results.jsonl (eval/corpus/provenance.py):
the gRParse commit, the image of every container in --compose-project with
its digest and revision label, the corpus hash and file count, the runner
config and UTC times, so two runs can be compared by what produced them.
scripts/eval-corpus.sh is the one-command wrapper that brings a stack up
from published images and runs this plus analyze.py.

Exit codes: 0 every check passed on every evaluated document; 1 any failure
(or a skip under EVAL_REQUIRE / --require); 77 when configuration is missing,
the corpus directory is missing or empty, or gRParse is unreachable; 3 when
another run is writing to the same --out and --label, whatever is required.
"""

from __future__ import annotations

import contextlib
import fcntl
import os
import sys
import time
from collections.abc import Callable, Iterator, Mapping
from dataclasses import replace
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from s3.battery import Matrix, ObjectResult  # noqa: E402
from s3.config import ConfigError  # noqa: E402
from s3.run import log, skip  # noqa: E402

from corpus import analyze, provenance  # noqa: E402
from corpus.config import REPO, CorpusConfig  # noqa: E402
from corpus.evaluate import evaluate_corpus  # noqa: E402
from corpus.metrics import MetricsCollector, MetricsServer  # noqa: E402
from corpus.provenance import CorpusFile  # noqa: E402
from corpus.report import build_corpus_report, write_corpus_report  # noqa: E402
from corpus.resume import load_resume_journal  # noqa: E402
from corpus.run_manifest import Headline, RunManifest, Stack  # noqa: E402

SKIP = 77
IN_USE = 3


class RunInProgress(RuntimeError):
    """Another run is writing its journal and reports to the same directory."""


@contextlib.contextmanager
def only_run_in(run_out: Path) -> Iterator[None]:
    """Hold the run's directory until the run is over, or raise RunInProgress.

    A second run would delete the journal of the first one or, with --resume,
    cut the line it is writing. The lock ends with the process at the latest."""
    run_out.mkdir(parents=True, exist_ok=True)
    held = os.open(run_out, os.O_RDONLY)
    try:
        try:
            fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise RunInProgress(f"another run is writing to {run_out}") from error
        yield
    finally:
        os.close(held)


def start_manifest(
    config: CorpusConfig, run_out: Path, docker_runner: provenance.Runner | None = None
) -> RunManifest:
    """Record what is about to run, and refuse to resume a run on a different stack."""
    if config.compose_project:
        stack = provenance.stack_provenance(config.compose_project, docker_runner or provenance.docker_cli)
    else:
        stack = Stack.not_recorded("no --compose-project given")
    started_at = provenance.utc_now()
    grparse = provenance.grparse_commit(stack, config.grparse_commit)
    manifest = RunManifest(
        label=config.label,
        started_at=started_at,
        target=config.target,
        grparse=grparse,
        stack=stack,
        harness=provenance.harness_provenance(REPO),
        host=provenance.host_provenance(),
        config=provenance.config_provenance(config),
        run_id=provenance.run_id(started_at, grparse.commit, None),
    )
    prior = provenance.load_manifest(run_out / provenance.MANIFEST_NAME)
    if config.resume and prior is not None and (run_out / "results.jsonl").is_file():
        if provenance.stack_fingerprint(prior) != provenance.stack_fingerprint(manifest):
            raise provenance.ProvenanceError(
                f"refusing to resume {run_out}: the stack or gRParse commit differs from the run being resumed "
                "(start a new --label instead)"
            )
        manifest = replace(
            manifest,
            started_at=prior.started_at,
            resumed_at=(*prior.resumed_at, started_at),
            run_id=provenance.run_id(prior.started_at, grparse.commit, None),
        )
    provenance.write_manifest(run_out, manifest)
    return manifest


def finish_manifest(manifest: RunManifest, run_out: Path, *, exit_code: int, wall_seconds: float) -> RunManifest:
    """Hash the documents the run covered, add the headline counts, and stamp the finish."""
    journal = run_out / "results.jsonl"
    _, records = load_resume_journal(journal)
    identity, corpus_text = provenance.corpus_identity(
        CorpusFile(r.relpath, r.size_bytes, r.sha256) for r in records
    )
    if journal.is_file():
        overall = analyze.summarize_run(analyze.load_journal(journal))["overall"]
        headline = Headline(**{key: overall[key] for key in Headline.KEYS})
    else:
        headline = Headline.empty()
    manifest = replace(
        manifest,
        corpus=identity,
        run_id=provenance.run_id(manifest.started_at, manifest.grparse.commit, identity.sha256),
        headline=headline,
        finished_at=provenance.utc_now(),
        wall_seconds=round(wall_seconds, 2),
        exit_code=exit_code,
    )
    provenance.write_manifest(run_out, manifest, corpus_text)
    return manifest


def wait_for_service(client: Any, wait_seconds: float) -> Any:
    """GetServiceInfo, retried for up to ``wait_seconds`` while a fresh stack boots."""
    from scorecard.client import Unreachable

    deadline = time.monotonic() + max(0.0, wait_seconds)
    while True:
        try:
            return client.service_info()
        except Unreachable:
            if time.monotonic() >= deadline:
                raise
            time.sleep(2.0)


def main(
    argv: list[str] | None = None,
    env: Mapping[str, str] | None = None,
    client_factory: Callable[[str], Any] | None = None,
    on_start: Callable[[str | None], None] | None = None,
    docker_runner: provenance.Runner | None = None,
) -> int:
    env = os.environ if env is None else env
    require = (env.get("EVAL_REQUIRE") or "").strip().lower() not in ("", "0", "off", "false", "no")
    try:
        config = CorpusConfig.from_cli_and_env(argv, env, REPO, usage=__doc__)
    except ConfigError as error:
        return skip(str(error), require)

    if not config.corpus_dir.is_dir():
        return skip(f"corpus directory does not exist: {config.corpus_dir}", config.require)

    if client_factory is None:
        try:
            import grpc  # noqa: F401
            import grpc_tools  # noqa: F401
        except ImportError:
            return skip(
                "grpcio and grpcio-tools are not importable (use uv run --with grpcio --with grpcio-tools)",
                config.require,
            )
        from scorecard.client import GrparseClient

        client_factory = GrparseClient

    run_out = config.out / "corpus" / config.label
    try:
        with only_run_in(run_out):
            return evaluate(config, run_out, client_factory, on_start, docker_runner)
    except RunInProgress as error:
        print(f"IN USE: {error}", file=sys.stderr)
        return IN_USE


def evaluate(
    config: CorpusConfig,
    run_out: Path,
    client_factory: Callable[[str], Any],
    on_start: Callable[[str | None], None] | None,
    docker_runner: provenance.Runner | None,
) -> int:
    """One run in a directory of its own: the documents, the reports and the manifest. Returns the exit code."""
    from scorecard.client import Unreachable

    started = time.monotonic()

    try:
        manifest = start_manifest(config, run_out, docker_runner)
    except (provenance.ProvenanceError, provenance.ManifestError) as error:
        return skip(f"run provenance: {error}", config.require)
    results: list[ObjectResult] = []
    matrix = Matrix()
    notes: list[str] = []
    metrics = MetricsCollector(config.label, started_monotonic=started)
    service = "unknown"
    exit_code = 0
    resumed_count = 0

    server: MetricsServer | None = None
    metrics_url: str | None = None
    if config.metrics_port is not None and config.metrics_port >= 0:
        server = MetricsServer(metrics, port=config.metrics_port).start()
        metrics_url = server.url

    try:
        with client_factory(config.target) as client:
            info = wait_for_service(client, config.wait_seconds)
            service = f"{info.name} {info.version}"
            manifest = replace(manifest, service=service)
            provenance.write_manifest(run_out, manifest)
            resumed_count = evaluate_corpus(
                config,
                client,
                run_out=run_out,
                results=results,
                matrix=matrix,
                notes=notes,
                metrics=metrics,
                service=service,
                started=started,
                metrics_url=metrics_url,
                on_start=on_start,
                manifest=manifest,
            )
    except Unreachable as error:
        exit_code = skip(f"gRParse unreachable: {error}", config.require)
        if not results:
            if server is not None:
                server.close()
            return exit_code
        notes.append(f"run cut short: gRParse became unreachable ({error})")
    finally:
        metrics.mark_finished()
        if server is not None:
            server.close()

    if not results:
        return skip(f"no documents selected under {config.corpus_dir}", config.require)

    skipped_count = sum(1 for r in results if r.skipped)
    if exit_code == 0:
        if any(r.failed for r in results):
            exit_code = 1
        elif skipped_count and config.require:
            exit_code = 1
            notes.append("EVAL_REQUIRE: skipped documents count as failures")

    manifest = finish_manifest(manifest, run_out, exit_code=exit_code, wall_seconds=time.monotonic() - started)
    report = build_corpus_report(
        label=config.label,
        target=config.target,
        corpus_dir=config.corpus_dir,
        service=service,
        results=results,
        matrix=matrix,
        wall_seconds=time.monotonic() - started,
        notes=notes,
        exit_code=exit_code,
        resumed_count=resumed_count,
        metrics_url=metrics_url,
        manifest=manifest,
    )
    path = write_corpus_report(run_out, report, metrics)
    totals = report["totals"]
    log(
        f"documents: {totals['evaluated']} evaluated ({resumed_count} resumed), "
        f"{totals['skipped']} skipped, {totals['failed_objects']} with failures; "
        f"checks: {totals['checks_run']} run, {totals['checks_failed']} failed; report: {path}"
    )
    assert manifest.headline is not None and manifest.corpus is not None  # finish_manifest sets both
    for line in analyze.headline_lines(manifest.headline.to_json()):
        log(line.lstrip("- "))
    log(f"run {manifest.run_id}: gRParse {manifest.grparse.commit or 'commit not recorded'}, "
        f"corpus {manifest.corpus.sha256[:12]} ({manifest.corpus.files} files)")
    return exit_code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
