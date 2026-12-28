"""Coherence and sanitization tests for PHI Milestone 4 (W10, W11 / Candidate C) evidence."""

from __future__ import annotations

import json
import sys
import unittest
import xml.etree.ElementTree as ET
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

EXPECTED_M4_JSON = {
    "w10/type-api.json": ("W10", "V32", "kcenon/pacs_system#1396"),
    "w10/boundaries.json": ("W10", "V33", "kcenon/pacs_system#1396"),
    "w11/diagnostics.json": ("W11", "V34", "kcenon/pacs_system#1397"),
    "w11/nested.json": ("W11", "V35", "kcenon/pacs_system#1397"),
    "w11/parity.json": ("W11", "V36", "kcenon/pacs_system#1397"),
}


class PhiMilestone4EvidenceTests(unittest.TestCase):
    def test_v31_ownership_junit_xml_is_valid_and_sanitized(self) -> None:
        xml_path = PHI_DIR / "w10/ownership.xml"
        self.assertTrue(xml_path.is_file(), "Missing W10 V31 ownership.xml")
        raw = xml_path.read_text(encoding="utf-8")
        self.assertEqual(scan_sensitive_markers(raw, FORBIDDEN_MARKERS), [])
        self.assertNotIn("/Users/", raw)
        self.assertNotIn("/home/", raw)

        root = ET.fromstring(raw)
        testcases = list(root.iter("testcase"))
        self.assertGreaterEqual(len(testcases), 1)
        for tc in testcases:
            self.assertEqual(tc.findall("failure"), [])
            self.assertEqual(tc.findall("error"), [])

    def test_all_w10_w11_json_evidence_artifacts_are_valid_and_sanitized(self) -> None:
        for rel, (work_item, vid, issue_ref) in EXPECTED_M4_JSON.items():
            path = PHI_DIR / rel
            self.assertTrue(path.is_file(), f"Missing Milestone 4 evidence artifact: {rel}")
            raw = path.read_text(encoding="utf-8")
            leaks = scan_sensitive_markers(raw, FORBIDDEN_MARKERS)
            self.assertEqual(leaks, [], f"Sensitive marker leak in {rel}: {leaks}")
            self.assertNotIn("/Users/", raw, f"Host path leak in {rel}")
            self.assertNotIn("/home/", raw, f"Host path leak in {rel}")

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

    def test_v32_and_v33_ownership_and_handler_boundaries(self) -> None:
        tapi = json.loads((PHI_DIR / "w10/type-api.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(tapi["extra_patient_name_copies_vs_b"], 0)
        self.assertGreaterEqual(len(tapi["compile_time_guarantees"]), 8)
        self.assertGreaterEqual(len(tapi["runtime_checks_required_in_cpp"]), 3)

        bnd = json.loads((PHI_DIR / "w10/boundaries.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(bnd["forbidden_dependency_hits"], 0)
        self.assertTrue(bnd["ordinary_handler_blocked_from_raw_patient_record"])
        self.assertTrue(bnd["ordinary_handler_blocked_from_index_database"])
        self.assertTrue(bnd["foreign_session_permit_rejected"])
        self.assertTrue(bnd["foreign_subject_permit_rejected"])
        self.assertTrue(bnd["wrong_operation_permit_rejected"])
        self.assertTrue(bnd["authorized_candidate_c_writer_succeeded"])

    def test_v34_eight_paired_compiler_diagnostics_and_approved_writer(self) -> None:
        diag = json.loads((PHI_DIR / "w11/diagnostics.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(diag["control_b_compiled_count"], 8)
        self.assertEqual(diag["candidate_c_rejected_count"], 8)
        self.assertEqual(diag["missing_header_failures"], 0)
        self.assertTrue(diag["approved_writer_compiled"])
        self.assertTrue(diag["approved_writer_linked_and_executed"])
        self.assertTrue(diag["legacy_patient_record_control_compiled"])
        sinks = [p["sink"] for p in diag["paired_cases"]]
        self.assertEqual(
            sinks,
            [
                "string",
                "string_view",
                "stream",
                "format",
                "logger",
                "json_escape",
                "error_response",
                "nested_extraction_output",
            ],
        )
        for pair in diag["paired_cases"]:
            self.assertTrue(pair["control_b_compiled"])
            self.assertTrue(pair["candidate_c_rejected"])
            self.assertFalse(pair["missing_header_error"])
            self.assertTrue(pair["expected_type_reason_matched"])
            self.assertTrue(pair["diagnostic_location"])
            self.assertTrue(pair["diagnostic_reason"])

    def test_v35_nested_boundaries_and_v36_parity(self) -> None:
        nested = json.loads((PHI_DIR / "w11/nested.json").read_text(encoding="utf-8"))["summary"]
        self.assertTrue(nested["zero_copy_pointer_identity_preserved_across_nested_moves"])
        self.assertGreaterEqual(len(nested["container_construction_and_move_allowed"]), 6)
        self.assertGreaterEqual(len(nested["final_unapproved_sinks_rejected_after_extraction"]), 8)
        self.assertGreaterEqual(len(nested["residual_raw_cpp_paths"]), 3)

        parity = json.loads((PHI_DIR / "w11/parity.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(parity["live_w03_parity_vectors_executed"], 64)
        self.assertEqual(parity["live_w03_parity_mismatches"], 0)
        self.assertEqual(parity["durable_approval_scope_mismatches"], 0)
        self.assertEqual(parity["public_patient_record_diff_lines_vs_develop"], 0)
        self.assertTrue(parity["baseline_b_remains_default_profile"])
        self.assertTrue(parity["baseline_b_independently_evaluable"])
        self.assertEqual(parity["candidate_c_extra_patient_name_copies"], 0)


if __name__ == "__main__":
    unittest.main()
