"""The corpus runner's settings: the command line, then the environment, then
the defaults."""

from __future__ import annotations

import argparse
import os
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path

from s3.config import ConfigError, _flag, _globs, _int, _passwords

REPO = Path(__file__).resolve().parents[2]


@dataclass(frozen=True)
class CorpusConfig:
    corpus_dir: Path
    target: str
    out: Path
    label: str
    workers: int = 4
    repeat: int = 1
    include: tuple[str, ...] = ()
    exclude: tuple[str, ...] = ()
    max_docs: int | None = None
    resume: bool = False
    save_outputs: bool = True
    metrics_port: int | None = 0
    sniff_per_extension: int = 0
    require: bool = False
    convert_timeout: float = 600.0
    seconds_per_page: float = 1.5
    checkpoint_interval: int = 50
    compose_project: str | None = None
    grparse_commit: str | None = None
    wait_seconds: float = 0.0
    document_passwords: tuple[str, ...] = field(default=(), repr=False)
    calamine_leg: bool = True
    formula_enrichment: bool = False

    @property
    def max_in_flight(self) -> int:
        return max(1, 2 * self.workers)

    def deadline_for(self, pages: int) -> float:
        return max(self.convert_timeout, pages * self.seconds_per_page)

    @classmethod
    def from_cli_and_env(
        cls,
        argv: list[str] | None = None,
        env: Mapping[str, str] | None = None,
        repo_root: Path = REPO,
        usage: str | None = None,
    ) -> CorpusConfig:
        env = os.environ if env is None else env
        parser = argparse.ArgumentParser(
            description=usage,
            formatter_class=argparse.RawDescriptionHelpFormatter,
        )
        parser.add_argument("pos_corpus_dir", nargs="?", help="path to local corpus directory")
        parser.add_argument("--corpus-dir", dest="corpus_dir", help="path to local corpus directory (or EVAL_CORPUS_DIR)")
        parser.add_argument("--target", help="gRParse host:port (or GRPARSE_TARGET, default localhost:50051)")
        parser.add_argument("--out", type=Path, help="output root directory (or EVAL_OUT, default eval/out)")
        parser.add_argument("--label", help="run label (or EVAL_LABEL, default live)")
        parser.add_argument("--workers", type=int, help="concurrent worker threads (or EVAL_CONCURRENCY, default 4)")
        parser.add_argument("--repeat", type=int, help="conversions per document (or EVAL_CORPUS_REPEAT, default 1)")
        parser.add_argument("--include", action="append", default=[], help="comma-separated glob patterns to include")
        parser.add_argument("--exclude", action="append", default=[], help="comma-separated glob patterns to exclude")
        parser.add_argument("--max-docs", type=int, help="stop after evaluating N documents (or EVAL_CORPUS_MAX_DOCS)")
        parser.add_argument(
            "--resume",
            action=argparse.BooleanOptionalAction,
            default=None,
            help="skip files already recorded in results.jsonl (or EVAL_CORPUS_RESUME)",
        )
        parser.add_argument(
            "--save-outputs",
            action=argparse.BooleanOptionalAction,
            default=None,
            help="write outputs/<sha256[:2]>/<sha256>.{md,json} (default: true)",
        )
        parser.add_argument(
            "--metrics-port",
            type=int,
            default=None,
            help="HTTP port for /metrics (0 for ephemeral, negative to disable; or EVAL_RUNNER_METRICS_PORT)",
        )
        parser.add_argument(
            "--sniff-per-extension",
            type=int,
            default=None,
            help="documents per extension also parsed without an extension (default 0)",
        )
        parser.add_argument("--convert-timeout", type=float, default=None, help="per-document timeout in seconds")
        parser.add_argument("--seconds-per-page", type=float, default=None, help="extra deadline per PDF page in seconds")
        parser.add_argument(
            "--require",
            action=argparse.BooleanOptionalAction,
            default=None,
            help="treat skipped documents or missing prerequisites as failure (or EVAL_REQUIRE)",
        )
        parser.add_argument(
            "--calamine-leg",
            action=argparse.BooleanOptionalAction,
            default=None,
            help="workbooks must show the calamine leg beside libreoffice (or EVAL_CALAMINE_LEG, default true; "
            "--no-calamine-leg for a stack without the calamine profile)",
        )
        parser.add_argument("--passwords-file", help="optional UTF-8 file of candidate document passwords")
        parser.add_argument("--formula-enrichment", action="store_true",
                            help="request do_formula_enrichment (formula LaTeX) on every conversion")
        parser.add_argument(
            "--compose-project",
            help="compose project the stack runs as; every container's image is recorded in run.json "
            "(or EVAL_COMPOSE_PROJECT; unset records no images)",
        )
        parser.add_argument(
            "--grparse-commit",
            help="gRParse commit of a locally built image without a revision label (or EVAL_GRPARSE_COMMIT)",
        )
        parser.add_argument(
            "--wait-seconds",
            type=float,
            default=None,
            help="keep dialing GetServiceInfo this long before calling gRParse unreachable (or EVAL_WAIT_SECONDS, default 0)",
        )

        args = parser.parse_args(argv or [])

        raw_dir = args.corpus_dir or args.pos_corpus_dir or (env.get("EVAL_CORPUS_DIR") or "").strip()
        if not raw_dir:
            raise ConfigError("missing corpus directory: pass --corpus-dir or set EVAL_CORPUS_DIR")
        corpus_dir = Path(raw_dir)

        target = (args.target or env.get("GRPARSE_TARGET") or "localhost:50051").strip()
        out = args.out or Path(env.get("EVAL_OUT") or (repo_root / "eval" / "out"))
        label = (args.label or env.get("EVAL_LABEL") or "live").strip()

        workers = args.workers if args.workers is not None else (_int(env, "EVAL_CONCURRENCY", 4) or 4)
        if workers < 1:
            raise ConfigError(f"--workers / EVAL_CONCURRENCY must be at least 1, got {workers}")

        repeat = args.repeat if args.repeat is not None else (_int(env, "EVAL_CORPUS_REPEAT", 1) or 1)
        if repeat < 1:
            raise ConfigError(f"--repeat / EVAL_CORPUS_REPEAT must be at least 1, got {repeat}")

        inc_parts = list(_globs(env.get("EVAL_CORPUS_INCLUDE")))
        for item in args.include:
            inc_parts.extend(_globs(item))
        exc_parts = list(_globs(env.get("EVAL_CORPUS_EXCLUDE")))
        for item in args.exclude:
            exc_parts.extend(_globs(item))

        max_docs = args.max_docs if args.max_docs is not None else _int(env, "EVAL_CORPUS_MAX_DOCS", None)
        if max_docs is not None and max_docs < 1:
            raise ConfigError(f"--max-docs must be positive, got {max_docs}")

        resume = args.resume if args.resume is not None else _flag(env, "EVAL_CORPUS_RESUME", False)
        save_outputs = args.save_outputs if args.save_outputs is not None else _flag(env, "EVAL_CORPUS_SAVE_OUTPUTS", True)
        require = args.require if args.require is not None else _flag(env, "EVAL_REQUIRE", False)
        calamine_leg = (
            args.calamine_leg if args.calamine_leg is not None else _flag(env, "EVAL_CALAMINE_LEG", True)
        )

        if args.metrics_port is not None:
            metrics_port: int | None = args.metrics_port
        elif (env.get("EVAL_RUNNER_METRICS_PORT") or "").strip() != "":
            try:
                metrics_port = int(env["EVAL_RUNNER_METRICS_PORT"])
            except ValueError as err:
                raise ConfigError(
                    f"EVAL_RUNNER_METRICS_PORT must be an integer, got {env['EVAL_RUNNER_METRICS_PORT']!r}"
                ) from err
        else:
            metrics_port = 0

        sniff = (
            args.sniff_per_extension
            if args.sniff_per_extension is not None
            else (_int(env, "EVAL_CORPUS_SNIFF_PER_EXTENSION", 0) or 0)
        )
        timeout = (
            float(args.convert_timeout)
            if args.convert_timeout is not None
            else float(_int(env, "EVAL_CORPUS_CONVERT_TIMEOUT", 600) or 600)
        )
        spp = (
            float(args.seconds_per_page)
            if args.seconds_per_page is not None
            else float(env.get("EVAL_CORPUS_SECONDS_PER_PAGE") or 1.5)
        )

        pwd_env = dict(env)
        if args.passwords_file:
            pwd_env["EVAL_S3_PASSWORDS_FILE"] = args.passwords_file
        elif env.get("EVAL_CORPUS_PASSWORDS_FILE"):
            pwd_env["EVAL_S3_PASSWORDS_FILE"] = env["EVAL_CORPUS_PASSWORDS_FILE"]
        passwords = _passwords(pwd_env)

        wait_seconds = (
            float(args.wait_seconds)
            if args.wait_seconds is not None
            else float(env.get("EVAL_WAIT_SECONDS") or 0)
        )

        return cls(
            corpus_dir=corpus_dir,
            target=target,
            out=out,
            label=label,
            workers=workers,
            repeat=repeat,
            include=tuple(inc_parts),
            exclude=tuple(exc_parts),
            max_docs=max_docs,
            resume=resume,
            save_outputs=save_outputs,
            metrics_port=metrics_port,
            sniff_per_extension=sniff,
            require=require,
            convert_timeout=timeout,
            seconds_per_page=spp,
            compose_project=(args.compose_project or env.get("EVAL_COMPOSE_PROJECT") or "").strip() or None,
            grparse_commit=(args.grparse_commit or env.get("EVAL_GRPARSE_COMMIT") or "").strip() or None,
            wait_seconds=wait_seconds,
            document_passwords=passwords,
            calamine_leg=calamine_leg,
            formula_enrichment=args.formula_enrichment,
        )
