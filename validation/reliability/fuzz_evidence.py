#!/usr/bin/env python3
"""Record and aggregate SHA-bound fuzz campaign evidence for #1326/#1328."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

EXPECTED_TARGETS = (
    "fuzz_dicom_file_parser",
    "fuzz_implicit_vr_codec",
    "fuzz_explicit_vr_codec",
    "fuzz_pdu_decoder",
    "fuzz_rle_codec",
    "fuzz_dimse_message",
)


def compute_seed_manifest(seed_dir: Path) -> tuple[dict[str, str], str]:
    """Return sorted {filename: sha256} map and aggregate seed corpus digest."""
    if not seed_dir.is_dir():
        raise ValueError(f"seed corpus directory does not exist: {seed_dir}")
    files: dict[str, str] = {}
    for path in sorted(seed_dir.iterdir()):
        if path.is_file() and path.suffix == ".bin":
            files[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
    if not files:
        raise ValueError(f"no .bin seed files found in {seed_dir}")
    digest_payload = json.dumps(files, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return files, hashlib.sha256(digest_payload).hexdigest()


def parse_libfuzzer_stats(output: str) -> tuple[int | None, int | None]:
    """Extract executed unit count and peak RSS (MB) from libFuzzer output."""
    units_match = re.findall(r"stat::number_of_executed_units:\s*(\d+)", output)
    rss_match = re.findall(r"stat::peak_rss_mb:\s*(\d+)", output)
    executed_units = int(units_match[-1]) if units_match else None
    peak_rss_mb = int(rss_match[-1]) if rss_match else None
    return executed_units, peak_rss_mb


def run_process(cmd: list[str]) -> tuple[int, str]:
    """Run a child command and return (exit_code, combined_output)."""
    completed = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
    )
    if completed.stdout:
        sys.stdout.write(completed.stdout)
        sys.stdout.flush()
    return completed.returncode, completed.stdout


def cmd_record(args: argparse.Namespace) -> int:
    seed_dir = Path(args.seed_dir)
    corpus_dir = Path(args.corpus_dir)
    artifacts_dir = Path(args.artifacts_dir)
    output_path = Path(args.output)

    corpus_dir.mkdir(parents=True, exist_ok=True)
    artifacts_dir.mkdir(parents=True, exist_ok=True)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    seed_files, seed_digest = compute_seed_manifest(seed_dir)

    # Replay the deterministic seed corpus using a clean temporary copy so the
    # tracked seed_corpus directory can never be modified by libFuzzer.
    with tempfile.TemporaryDirectory(prefix=f"{args.target}-seeds-") as tmp_dir:
        tmp_seeds = Path(tmp_dir)
        for name in seed_files:
            shutil.copy2(seed_dir / name, tmp_seeds / name)
        replay_cmd = [
            args.binary,
            str(tmp_seeds),
            "-runs=0",
            f"-artifact_prefix={artifacts_dir}/",
        ]
        replay_exit, replay_output = run_process(replay_cmd)

    fuzz_exit = 0
    fuzz_output = ""
    if not args.skip_fuzz:
        fuzz_cmd = [
            args.binary,
            str(corpus_dir),
            f"-max_total_time={args.duration}",
            f"-max_len={args.max_len}",
            "-print_final_stats=1",
            f"-artifact_prefix={artifacts_dir}/",
        ]
        if args.dict:
            fuzz_cmd.insert(2, f"-dict={args.dict}")
        fuzz_exit, fuzz_output = run_process(fuzz_cmd)

    executed_units, peak_rss_mb = parse_libfuzzer_stats(
        replay_output + "\n" + fuzz_output
    )
    crash_artifacts = sorted(
        path.name for path in artifacts_dir.iterdir() if path.is_file()
    )
    ok = replay_exit == 0 and fuzz_exit == 0 and not crash_artifacts

    record = {
        "schema_version": 1,
        "kind": "fuzz_target",
        "source_revision": args.source_revision,
        "target": args.target,
        "seed_corpus_digest": seed_digest,
        "seed_files_count": len(seed_files),
        "seed_files": seed_files,
        "seed_replay_exit_code": replay_exit,
        "fuzz_exit_code": fuzz_exit,
        "fuzz_duration_seconds": 0 if args.skip_fuzz else args.duration,
        "executed_units": executed_units,
        "peak_rss_mb": peak_rss_mb,
        "crash_artifacts": crash_artifacts,
        "status": "passed" if ok else "failed",
        "tests": 1,
        "failed": 0 if ok else 1,
        "skipped": 0,
    }
    output_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    return 0 if ok else 1


def aggregate_records(
    records: list[dict],
    source_revision: str,
    expected_seed_digest: str | None = None,
) -> dict:
    """Validate and aggregate per-target fuzz evidence records."""
    errors: list[str] = []
    by_target: dict[str, dict] = {}

    for rec in records:
        if not isinstance(rec, dict) or rec.get("kind") != "fuzz_target":
            errors.append("invalid fuzz target evidence record")
            continue
        target = rec.get("target")
        if not isinstance(target, str) or target not in EXPECTED_TARGETS:
            errors.append(f"unknown fuzz target: {target!r}")
            continue
        if target in by_target:
            errors.append(f"duplicate evidence for target: {target}")
            continue
        by_target[target] = rec

    digests_seen: set[str] = set()
    for target in EXPECTED_TARGETS:
        rec = by_target.get(target)
        if rec is None:
            errors.append(f"missing fuzz target evidence: {target}")
            continue
        if rec.get("source_revision") != source_revision:
            errors.append(
                f"{target}: mismatched source_revision "
                f"({rec.get('source_revision')!r} != {source_revision!r})"
            )
        digest_val = rec.get("seed_corpus_digest")
        if not isinstance(digest_val, str) or not digest_val:
            errors.append(f"{target}: missing seed_corpus_digest")
        else:
            digests_seen.add(digest_val)
            if expected_seed_digest and digest_val != expected_seed_digest:
                errors.append(
                    f"{target}: seed_corpus_digest mismatch "
                    f"({digest_val} != {expected_seed_digest})"
                )
        if rec.get("seed_replay_exit_code") != 0:
            errors.append(
                f"{target}: seed replay exited {rec.get('seed_replay_exit_code')}"
            )
        if rec.get("fuzz_exit_code") != 0:
            errors.append(
                f"{target}: fuzzer exited {rec.get('fuzz_exit_code')}"
            )
        crashes = rec.get("crash_artifacts")
        if crashes:
            errors.append(f"{target}: crash artifacts produced: {crashes}")
        if rec.get("status") != "passed" or rec.get("failed") != 0:
            errors.append(f"{target}: status is {rec.get('status')!r}")

    if len(digests_seen) > 1:
        errors.append(
            f"inconsistent seed_corpus_digest across targets: {sorted(digests_seen)}"
        )

    final_digest = expected_seed_digest or (
        next(iter(digests_seen)) if len(digests_seen) == 1 else ""
    )
    ordered_targets = [by_target[t] for t in EXPECTED_TARGETS if t in by_target]
    failed_count = sum(1 for rec in ordered_targets if rec.get("status") != "passed")
    missing_count = len(EXPECTED_TARGETS) - len(ordered_targets)
    status = "passed" if not errors else "failed"

    return {
        "schema_version": 1,
        "kind": "fuzz_campaign",
        "source_revision": source_revision,
        "seed_corpus_digest": final_digest,
        "expected_targets": list(EXPECTED_TARGETS),
        "targets": ordered_targets,
        "status": status,
        "tests": len(EXPECTED_TARGETS),
        "failed": failed_count + missing_count if not errors else max(1, failed_count + missing_count),
        "skipped": 0,
        "errors": errors,
    }


def render_markdown_summary(campaign: dict) -> str:
    by_target = {row["target"]: row for row in campaign["targets"]}
    lines = [
        "# Fuzzing Results",
        "",
        f"- **Status:** {campaign['status'].upper()}",
        f"- **Source Revision:** `{campaign['source_revision']}`",
        f"- **Seed Corpus Digest:** `{campaign['seed_corpus_digest']}`",
        "",
        "| Target | Status | Seed Replay | Executed Units | Crash Artifacts |",
        "|--------|--------|-------------|----------------|-----------------|",
    ]
    for target in EXPECTED_TARGETS:
        row = by_target.get(target)
        if row is None:
            lines.append(f"| {target} | MISSING | - | - | - |")
            continue
        status_text = row["status"].upper()
        replay_code = row.get("seed_replay_exit_code")
        units = row.get("executed_units")
        units_str = str(units) if units is not None else "n/a"
        crashes = len(row.get("crash_artifacts") or [])
        lines.append(
            f"| {target} | {status_text} | exit {replay_code} | {units_str} | {crashes} |"
        )
    if campaign["errors"]:
        lines.extend(["", "## Validation Errors", ""])
        for err in campaign["errors"]:
            lines.append(f"- {err}")
    lines.append("")
    return "\n".join(lines)


def cmd_aggregate(args: argparse.Namespace) -> int:
    input_dir = Path(args.input_dir)
    expected_digest = None
    if args.seed_dir:
        _, expected_digest = compute_seed_manifest(Path(args.seed_dir))

    records: list[dict] = []
    if input_dir.is_dir():
        for path in sorted(input_dir.rglob("fuzz-evidence-*.json")):
            try:
                records.append(json.loads(path.read_text(encoding="utf-8")))
            except (OSError, json.JSONDecodeError) as exc:
                records.append({"kind": "invalid", "error": str(exc), "path": str(path)})

    campaign = aggregate_records(records, args.source_revision, expected_digest)
    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(json.dumps(campaign, indent=2) + "\n", encoding="utf-8")

    if args.summary_md:
        summary_path = Path(args.summary_md)
        summary_path.parent.mkdir(parents=True, exist_ok=True)
        with summary_path.open("a", encoding="utf-8") as handle:
            handle.write(render_markdown_summary(campaign))

    return 0 if campaign["status"] == "passed" else 1


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="subcommand", required=True)

    rec = sub.add_parser("record", help="Replay seed corpus, run fuzzer, and emit JSON evidence")
    rec.add_argument("--target", required=True, choices=EXPECTED_TARGETS)
    rec.add_argument("--binary", required=True)
    rec.add_argument("--seed-dir", required=True)
    rec.add_argument("--corpus-dir", required=True)
    rec.add_argument("--artifacts-dir", required=True)
    rec.add_argument("--dict", default="")
    rec.add_argument("--source-revision", required=True)
    rec.add_argument("--duration", type=int, default=120)
    rec.add_argument("--max-len", type=int, default=4096)
    rec.add_argument("--output", required=True)
    rec.add_argument("--skip-fuzz", action="store_true")

    agg = sub.add_parser("aggregate", help="Aggregate per-target fuzz evidence for one revision")
    agg.add_argument("--input-dir", required=True)
    agg.add_argument("--source-revision", required=True)
    agg.add_argument("--seed-dir", default="")
    agg.add_argument("--output", required=True)
    agg.add_argument("--summary-md", default="")

    return parser


def main() -> int:
    args = build_parser().parse_args()
    if args.subcommand == "record":
        return cmd_record(args)
    return cmd_aggregate(args)


if __name__ == "__main__":
    raise SystemExit(main())
