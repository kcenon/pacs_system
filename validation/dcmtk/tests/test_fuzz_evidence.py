import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "validation/reliability"))
import fuzz_evidence  # noqa: E402


def write_mock_fuzzer(path: Path) -> None:
    script = """#!/usr/bin/env python3
import os
from pathlib import Path
import sys

args = sys.argv[1:]
corpus = Path(args[0])
runs_zero = "-runs=0" in args
prefix = ""
for arg in args:
    if arg.startswith("-artifact_prefix="):
        prefix = arg.split("=", 1)[1]

if os.environ.get("MOCK_FAIL_REPLAY") == "1" and runs_zero:
    print("simulated replay failure", file=sys.stderr)
    raise SystemExit(77)

if os.environ.get("MOCK_CRASH") == "1" and not runs_zero:
    Path(prefix + "crash-deadbeef").write_bytes(b"boom")
    print("stat::number_of_executed_units: 42", file=sys.stderr)
    print("stat::peak_rss_mb: 32", file=sys.stderr)
    raise SystemExit(1)

count = len(list(corpus.iterdir()))
print(f"stat::number_of_executed_units: {count if runs_zero else 1234}", file=sys.stderr)
print("stat::peak_rss_mb: 48", file=sys.stderr)
"""
    path.write_text(script, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class FuzzEvidenceTests(unittest.TestCase):
    def test_record_passes_and_emits_sha_bound_json(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            mock_bin = tmp_path / "mock_fuzzer"
            write_mock_fuzzer(mock_bin)
            out_json = tmp_path / "evidence.json"

            completed = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "validation/reliability/fuzz_evidence.py"),
                    "record",
                    "--target",
                    "fuzz_dicom_file_parser",
                    "--binary",
                    str(mock_bin),
                    "--seed-dir",
                    str(ROOT / "fuzz/seed_corpus"),
                    "--corpus-dir",
                    str(tmp_path / "corpus"),
                    "--artifacts-dir",
                    str(tmp_path / "artifacts"),
                    "--dict",
                    str(ROOT / "fuzz/dicom.dict"),
                    "--source-revision",
                    "deadbeef1234",
                    "--duration",
                    "5",
                    "--output",
                    str(out_json),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data["status"], "passed")
            self.assertEqual(data["source_revision"], "deadbeef1234")
            self.assertGreaterEqual(data["seed_files_count"], 16)
            self.assertEqual(data["executed_units"], 1234)
            self.assertEqual(data["peak_rss_mb"], 48)
            self.assertEqual(data["crash_artifacts"], [])

    def test_record_fails_when_crash_artifact_or_replay_failure_occurs(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            mock_bin = tmp_path / "mock_fuzzer"
            write_mock_fuzzer(mock_bin)

            out_crash = tmp_path / "crash.json"
            crash_env = dict(os.environ, MOCK_CRASH="1")
            res_crash = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "validation/reliability/fuzz_evidence.py"),
                    "record",
                    "--target",
                    "fuzz_pdu_decoder",
                    "--binary",
                    str(mock_bin),
                    "--seed-dir",
                    str(ROOT / "fuzz/seed_corpus"),
                    "--corpus-dir",
                    str(tmp_path / "corpus1"),
                    "--artifacts-dir",
                    str(tmp_path / "artifacts1"),
                    "--source-revision",
                    "rev1",
                    "--output",
                    str(out_crash),
                ],
                env=crash_env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_crash.returncode, 0)
            crash_data = json.loads(out_crash.read_text(encoding="utf-8"))
            self.assertEqual(crash_data["status"], "failed")
            self.assertEqual(crash_data["crash_artifacts"], ["crash-deadbeef"])

            out_replay = tmp_path / "replay_fail.json"
            replay_env = dict(os.environ, MOCK_FAIL_REPLAY="1")
            res_replay = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "validation/reliability/fuzz_evidence.py"),
                    "record",
                    "--target",
                    "fuzz_rle_codec",
                    "--binary",
                    str(mock_bin),
                    "--seed-dir",
                    str(ROOT / "fuzz/seed_corpus"),
                    "--corpus-dir",
                    str(tmp_path / "corpus2"),
                    "--artifacts-dir",
                    str(tmp_path / "artifacts2"),
                    "--source-revision",
                    "rev1",
                    "--output",
                    str(out_replay),
                ],
                env=replay_env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_replay.returncode, 0)
            replay_data = json.loads(out_replay.read_text(encoding="utf-8"))
            self.assertEqual(replay_data["seed_replay_exit_code"], 77)
            self.assertEqual(replay_data["status"], "failed")

    def test_aggregate_requires_all_targets_and_matching_revision_and_digest(self):
        _, seed_digest = fuzz_evidence.compute_seed_manifest(ROOT / "fuzz/seed_corpus")

        def make_valid_records(rev="abc123", digest=seed_digest):
            return [
                {
                    "schema_version": 1,
                    "kind": "fuzz_target",
                    "source_revision": rev,
                    "target": target,
                    "seed_corpus_digest": digest,
                    "seed_replay_exit_code": 0,
                    "fuzz_exit_code": 0,
                    "executed_units": 500,
                    "crash_artifacts": [],
                    "status": "passed",
                    "failed": 0,
                }
                for target in fuzz_evidence.EXPECTED_TARGETS
            ]

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            inputs = tmp_path / "inputs"
            inputs.mkdir()
            for rec in make_valid_records():
                (inputs / f"fuzz-evidence-{rec['target']}.json").write_text(
                    json.dumps(rec), encoding="utf-8"
                )
            out_path = tmp_path / "fuzz-evidence.json"
            summary_md = tmp_path / "summary.md"
            ok = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "validation/reliability/fuzz_evidence.py"),
                    "aggregate",
                    "--input-dir",
                    str(inputs),
                    "--seed-dir",
                    str(ROOT / "fuzz/seed_corpus"),
                    "--source-revision",
                    "abc123",
                    "--output",
                    str(out_path),
                    "--summary-md",
                    str(summary_md),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
            campaign = json.loads(out_path.read_text(encoding="utf-8"))
            self.assertEqual(campaign["status"], "passed")
            self.assertEqual(campaign["tests"], len(fuzz_evidence.EXPECTED_TARGETS))
            self.assertIn("fuzz_dimse_message", summary_md.read_text(encoding="utf-8"))

        # Negative assertions in pure Python aggregation
        self.assertEqual(
            fuzz_evidence.aggregate_records(make_valid_records()[:-1], "abc123", seed_digest)["status"],
            "failed",
        )
        mismatched_rev = make_valid_records()
        mismatched_rev[0]["source_revision"] = "other"
        self.assertEqual(
            fuzz_evidence.aggregate_records(mismatched_rev, "abc123", seed_digest)["status"],
            "failed",
        )
        mismatched_digest = make_valid_records()
        mismatched_digest[1]["seed_corpus_digest"] = "0" * 64
        self.assertEqual(
            fuzz_evidence.aggregate_records(mismatched_digest, "abc123", seed_digest)["status"],
            "failed",
        )


if __name__ == "__main__":
    unittest.main()
