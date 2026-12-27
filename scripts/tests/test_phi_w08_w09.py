"""Coherence and sanitization tests for PHI Milestone 3 (W08, W09 / Baseline B) evidence."""

from __future__ import annotations

import json
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PHI_DIR = ROOT / "validation/phi"
sys.path.insert(0, str(ROOT / "validation/dcmtk"))
from redaction import scan_sensitive_markers  # noqa: E402

FORBIDDEN_MARKERS = (
    "SAMPLE^A",
    "SAMPLE^B",
    "합성^시험",
    "SYNTHETIC-SECRET-TOKEN",
    "Bearer ",
)

EXPECTED_M3_JSON = {
    "w08/ordering.json": ("W08", "V22", "kcenon/pacs_system#1394"),
    "w08/fail-closed.json": ("W08", "V23", "kcenon/pacs_system#1394"),
    "w08/binding.json": ("W08", "V24", "kcenon/pacs_system#1394"),
    "w08/headers.json": ("W08", "V25", "kcenon/pacs_system#1394"),
    "w08/compatibility.json": ("W08", "V26", "kcenon/pacs_system#1394"),
    "w09/recovery.json": ("W09", "V27", "kcenon/pacs_system#1395"),
    "w09/retries.json": ("W09", "V28", "kcenon/pacs_system#1395"),
    "w09/sinks.json": ("W09", "V29", "kcenon/pacs_system#1395"),
    "w09/isolation.json": ("W09", "V30", "kcenon/pacs_system#1395"),
}


class PhiMilestone3EvidenceTests(unittest.TestCase):
    def test_all_w08_w09_json_evidence_artifacts_are_valid_and_sanitized(self) -> None:
        for rel, (work_item, vid, issue_ref) in EXPECTED_M3_JSON.items():
            path = PHI_DIR / rel
            self.assertTrue(path.is_file(), f"Missing Milestone 3 evidence artifact: {rel}")
            raw = path.read_text(encoding="utf-8")
            leaks = scan_sensitive_markers(raw, FORBIDDEN_MARKERS)
            self.assertEqual(leaks, [], f"Sensitive marker leak in {rel}: {leaks}")

            data = json.loads(raw)
            self.assertEqual(data["work_item"], work_item)
            self.assertEqual(data["verification_id"], vid)
            self.assertEqual(data["issue_ref"], issue_ref)
            self.assertEqual(data["status"], "passed")
            self.assertTrue(data["synthetic_only"])
            self.assertEqual(data["sensitive_marker_leaks"], 0)
            self.assertGreaterEqual(data["executed_case_count"], 1)
            self.assertEqual(data["executed_case_count"], data["expected_case_count"])
            for case in data["executed_cases"]:
                self.assertEqual(case["status"], "passed", f"Failed case in {rel}: {case}")

    def test_w08_headers_records_all_64_live_w03_vectors(self) -> None:
        data = json.loads((PHI_DIR / "w08/headers.json").read_text(encoding="utf-8"))
        summary = data["summary"]
        self.assertEqual(summary["live_w03_vector_count"], 64)
        self.assertTrue(summary["head_zero_body_and_no_sensitive_length_leak"])
        self.assertTrue(summary["wildcard_cors_suppressed_in_protected_mode"])
        self.assertTrue(summary["uniform_404_across_removed_foreign_unissued_expired_deleted_raw_refs"])

    def test_w09_sinks_and_baseline_b_isolation_invariants(self) -> None:
        sinks = json.loads((PHI_DIR / "w09/sinks.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(
            sinks["positive_control_markers_detected"],
            sinks["positive_control_markers_tested"],
        )
        self.assertGreaterEqual(sinks["positive_control_markers_detected"], 4)
        self.assertEqual(sinks["commands_jsonl_leaks"], 0)
        self.assertEqual(sinks["browser_seed_log_leaks"], 0)
        self.assertGreaterEqual(len(sinks["sinks_verified"]), 10)

        iso = json.loads((PHI_DIR / "w09/isolation.json").read_text(encoding="utf-8"))["summary"]
        self.assertTrue(iso["baseline_b_frozen"])
        self.assertEqual(iso["read_locks_held_during_audit_sync"], 0)
        self.assertEqual(iso["read_locks_held_during_transmission"], 0)
        self.assertEqual(iso["lost_ingested_objects_count"], 0)
        self.assertTrue(iso["stow_rs_ingestion_survived_read_and_approval_failures"])
        self.assertTrue(iso["c_store_ingestion_survived_read_and_approval_failures"])
        self.assertIn("POST /dicomweb/studies", iso["allowed_routes"])
        self.assertIn("C-STORE SCP", iso["allowed_routes"])
        self.assertIn("GET/HEAD /dicomweb/studies*", iso["closed_routes"])
        self.assertIn("/api/v1/patients*", iso["closed_routes"])


if __name__ == "__main__":
    unittest.main()
