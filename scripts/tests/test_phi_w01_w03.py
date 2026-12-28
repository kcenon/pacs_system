"""Tests for PHI W01-W03 disclosure policy, log redaction, baseline capture, and v2 contract."""

from __future__ import annotations

import copy
import csv
import importlib.util
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCMTK_DIR = ROOT / "validation/dcmtk"
PHI_DIR = ROOT / "validation/phi"

sys.path.insert(0, str(DCMTK_DIR))
import redaction  # noqa: E402

sys.path.insert(0, str(PHI_DIR / "w02"))
import capture_baseline  # noqa: E402

sys.path.insert(0, str(PHI_DIR / "w03"))
import contract_validator  # noqa: E402


def _load_run_module():
    inserted_stub = False
    if "pydicom" not in sys.modules:
        sys.modules["pydicom"] = types.ModuleType("pydicom")
        inserted_stub = True
    try:
        spec = importlib.util.spec_from_file_location("dcmtk_run", DCMTK_DIR / "run.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module, inserted_stub
    except Exception:
        if inserted_stub:
            sys.modules.pop("pydicom", None)
        raise


class PhiW01PolicyTests(unittest.TestCase):
    def test_w01_inventory_and_decisions_cover_all_required_surfaces(self):
        errors = contract_validator.validate_w01_artifacts(PHI_DIR / "w01")
        self.assertEqual(errors, [])

        with (PHI_DIR / "w01/inventory.csv").open("r", encoding="utf-8", newline="") as fh:
            rows = list(csv.DictReader(fh))
        self.assertGreaterEqual(len(rows), 20)
        ids = [row["id"] for row in rows]
        self.assertEqual(len(ids), len(set(ids)))

        by_path = {row["path_or_symbol"]: row for row in rows}
        self.assertEqual(by_path["GET /api/v1/audit/*"]["pilot_status"], "enabled_admin_only_isolated")
        self.assertIn("release_scopes", by_path["GET /api/v1/audit/*"]["blocked_fields"])
        self.assertEqual(by_path["C-STORE SCP & POST /dicomweb/studies (STOW-RS)"]["pilot_status"], "enabled_isolated")


class PhiW02RedactionAndBaselineTests(unittest.TestCase):
    def test_redact_command_args_masks_headers_flags_and_urls(self):
        synthetic_bearer = "SYNTHETIC-TEST-TOKEN-W02-ALPHA"
        synthetic_api_key = "SYNTHETIC-API-KEY-W02-BETA"
        synthetic_pass = "SYNTHETIC-PASS-W02-GAMMA"
        original = [
            "curl",
            "-sS",
            "-H",
            f"Authorization: Bearer {synthetic_bearer}",
            "-H",
            "Accept: application/dicom+json",
            f"--header=X-Api-Key: {synthetic_api_key}",
            "--token",
            synthetic_bearer,
            f"--password={synthetic_pass}",
            f"https://127.0.0.1:8443/api/v2/patients?limit=20&access_token={synthetic_bearer}",
        ]
        snapshot = list(original)
        sanitized = redaction.redact_command_args(original)

        # Must not mutate caller arguments
        self.assertEqual(original, snapshot)
        joined = " ".join(sanitized)
        self.assertNotIn(synthetic_bearer, joined)
        self.assertNotIn(synthetic_api_key, joined)
        self.assertNotIn(synthetic_pass, joined)
        self.assertIn("Authorization: Bearer [REDACTED]", sanitized)
        self.assertIn("Accept: application/dicom+json", sanitized)
        self.assertIn("--header=X-Api-Key: [REDACTED]", sanitized)
        self.assertIn("--password=[REDACTED]", sanitized)
        self.assertIn("limit=20", joined)
        self.assertIn("access_token=%5BREDACTED%5D", joined)

    def test_validation_command_redacts_logs_and_jsonl_while_passing_real_args(self):
        run_mod, inserted_stub = _load_run_module()
        if inserted_stub:
            self.addCleanup(lambda: sys.modules.pop("pydicom", None))

        synthetic_bearer = "SYNTHETIC-TEST-TOKEN-W02-RUNNER"
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "run-out"
            args = types.SimpleNamespace(
                output=str(out_dir),
                build_dir=str(ROOT / "build"),
                profile="uncompressed",
                source_revision="synthetic-rev",
                source_digest="synthetic-digest",
            )
            runner = run_mod.Validation(args)
            runner.current = "w02-redaction-probe"
            stdout = runner.command([
                sys.executable,
                "-c",
                "import sys; print('RECEIVED:' + ' '.join(sys.argv[1:]))",
                "-H",
                f"Authorization: Bearer {synthetic_bearer}",
                "--safe-flag",
                "value",
            ])

            # Child process received real argument and stdout returned uncorrupted to caller
            self.assertIn(synthetic_bearer, stdout)
            self.assertIn("--safe-flag value", stdout)

            # Persisted log, commands.jsonl, and in-memory command_results are redacted
            log_text = (out_dir / "w02-redaction-probe.log").read_text(encoding="utf-8")
            jsonl_text = (out_dir / "commands.jsonl").read_text(encoding="utf-8")
            self.assertNotIn(synthetic_bearer, log_text)
            self.assertNotIn(synthetic_bearer, jsonl_text)
            self.assertIn("[REDACTED]", log_text)
            self.assertIn("[REDACTED]", jsonl_text)
            self.assertNotIn(synthetic_bearer, json.dumps(runner.command_results))

    def test_reconcile_inventory_catches_omissions_and_missing_live_db(self):
        expected = ["case-1", "case-2", "case-3"]
        ok_db = {"live_db_verified": True, "patient_reads": 2, "patient_writes": 2, "audit_writes": 1}
        good = capture_baseline.reconcile_inventory(expected, expected, expected, ok_db)
        self.assertEqual(good["status"], "passed")

        omitted = capture_baseline.reconcile_inventory(expected, expected, expected[:-1], ok_db)
        self.assertEqual(omitted["status"], "failed")
        self.assertEqual(omitted["missing_executed"], ["case-3"])

        skipped_db = capture_baseline.reconcile_inventory(
            expected,
            expected,
            expected,
            {"live_db_verified": False, "patient_reads": 0, "patient_writes": 0, "audit_writes": 0},
        )
        self.assertEqual(skipped_db["status"], "failed")
        self.assertIn("no_live_database_operations", skipped_db["errors"])

    def test_w02_artifacts_exist_and_pass_self_checks(self):
        inventory = json.loads((PHI_DIR / "w02/inventory.json").read_text(encoding="utf-8"))
        baseline = json.loads((PHI_DIR / "w02/baseline.json").read_text(encoding="utf-8"))

        self.assertEqual(inventory["reconciliation"]["status"], "passed")
        self.assertTrue(inventory["negative_detectors"]["omitted_case_detected"]["detected"])
        self.assertTrue(inventory["negative_detectors"]["missing_live_db_detected"]["detected"])

        self.assertEqual(baseline["run_kind"], "diagnostic_baseline")
        self.assertEqual(baseline["baseline_label"], "A")
        self.assertTrue(baseline["redaction_self_test"]["passed"])
        self.assertEqual(baseline["redaction_self_test"]["marker_leaks_after_redaction"], 0)
        self.assertNotIn("SYNTHETIC-TEST-TOKEN-W02-ALPHA", json.dumps(baseline))


class PhiW03ContractTests(unittest.TestCase):
    def setUp(self):
        self.expected_data = json.loads((PHI_DIR / "w03/expected.json").read_text(encoding="utf-8"))
        self.budgets_data = json.loads((PHI_DIR / "w03/budgets.json").read_text(encoding="utf-8"))

    def test_expected_vectors_and_budgets_are_complete_and_valid(self):
        self.assertEqual(contract_validator.validate_expected_vectors(self.expected_data), [])
        self.assertEqual(contract_validator.validate_budgets(self.budgets_data), [])

        # Missing decision budget must be rejected
        broken_budgets = copy.deepcopy(self.budgets_data)
        del broken_budgets["baseline_b_absolute_budgets"]["counts_p95_ms_max"]
        self.assertTrue(contract_validator.validate_budgets(broken_budgets))

    def test_contract_matrix_passes_all_64_cases_and_v06_invariants(self):
        report = contract_validator.run_contract_matrix(self.expected_data)
        self.assertEqual(report["status"], "passed", report["failures"])
        self.assertEqual(report["total_cases"], 64)
        self.assertEqual(report["passed_cases"], 64)
        self.assertEqual(report["failed_cases"], 0)
        self.assertEqual(report["legacy_server_patient_requests_after_t064"], 0)
        self.assertTrue(report["omitted_fields_preserved"])
        self.assertTrue(report["empty_page_distinct_from_denial"])

    def test_contract_validator_rejects_leaked_fields_and_missing_headers(self):
        valid_headers = {
            "Cache-Control": "no-store",
            "X-PACS-Contract-Version": "2.0",
            "X-PACS-Request-Ref": "req-1",
            "X-PACS-Release-Ref": "rel-1",
        }
        # Leaking pk
        errs_pk = contract_validator.validate_response_against_contract(
            subject="U2",
            operation="detail",
            status=200,
            headers=valid_headers,
            body={"patient_ref": "ref-1", "patient_id": "TEST-002", "pk": 42},
            expected_data=self.expected_data,
        )
        self.assertTrue(any("blocked keys leaked" in e for e in errs_pk))

        # Leaking patient_name to U2
        errs_name = contract_validator.validate_response_against_contract(
            subject="U2",
            operation="detail",
            status=200,
            headers=valid_headers,
            body={"patient_ref": "ref-1", "patient_id": "TEST-002", "patient_name": "SAMPLE^A"},
            expected_data=self.expected_data,
        )
        self.assertTrue(any("unpermitted fields leaked" in e for e in errs_name))

        # Missing Cache-Control: no-store
        no_cache_headers = dict(valid_headers)
        no_cache_headers.pop("Cache-Control")
        errs_hdr = contract_validator.validate_response_against_contract(
            subject="U1",
            operation="counts",
            status=200,
            headers=no_cache_headers,
            body={"total_patients": 2, "total_studies": 3},
            expected_data=self.expected_data,
        )
        self.assertTrue(any("Cache-Control" in e for e in errs_hdr))

    def test_api_reference_security_documents_v2_endpoints_and_headers(self):
        doc = (ROOT / "docs/API_REFERENCE_SECURITY.md").read_text(encoding="utf-8")
        for needle in (
            "/api/v2",
            "/capabilities",
            "/dashboard/counts",
            "/patients/<patient_ref>",
            "X-PACS-Contract-Version",
            "X-PACS-Request-Ref",
            "X-PACS-Release-Ref",
            "Cache-Control: no-store",
            "release_approvals.db",
        ):
            self.assertIn(needle, doc)


if __name__ == "__main__":
    unittest.main()
