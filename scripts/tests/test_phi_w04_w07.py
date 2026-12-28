"""Coherence tests for Milestone 2 (PHI W04, W05, W07) evidence artifacts."""

from __future__ import annotations

import json
import sys
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PHI_DIR = ROOT / "validation/phi"
sys.path.insert(0, str(ROOT / "validation/dcmtk"))
import redaction  # noqa: E402

FORBIDDEN_MARKERS = (
    "SAMPLE^A",
    "SAMPLE^B",
    "합성^시험",
    "SYNTHETIC-SECRET-TOKEN",
    "Bearer ",
)

EXPECTED_JSON_ARTIFACTS = (
    ("w04/query-plan.json", "W04", "V08"),
    ("w04/pages.json", "W04", "V09"),
    ("w04/filter.json", "W04", "V10"),
    ("w04/snapshot.json", "W04", "V11"),
    ("w05/authorization.json", "W05", "V13"),
    ("w05/routes.json", "W05", "V14"),
    ("w05/context.json", "W05", "V15"),
    ("w07/migration.json", "W07", "V18"),
    ("w07/event-keys.json", "W07", "V19"),
    ("w07/audit-storage.json", "W07", "V20"),
    ("w07/retention.json", "W07", "V21"),
)


class PhiMilestone2EvidenceTests(unittest.TestCase):
    def test_all_w04_w05_w07_json_evidence_artifacts_are_valid_and_sanitized(self):
        for rel_path, expected_work_item, expected_vid in EXPECTED_JSON_ARTIFACTS:
            path = PHI_DIR / rel_path
            self.assertTrue(path.is_file(), f"Missing evidence artifact: {rel_path}")
            raw_text = path.read_text(encoding="utf-8")
            self.assertEqual(
                redaction.scan_sensitive_markers(raw_text, FORBIDDEN_MARKERS),
                [],
                f"Sensitive marker leaked in {rel_path}",
            )

            data = json.loads(raw_text)
            self.assertEqual(data["work_item"], expected_work_item)
            self.assertEqual(data["verification_id"], expected_vid)
            self.assertEqual(data["status"], "passed")
            self.assertTrue(data["synthetic_only"])
            self.assertGreater(data["executed_case_count"], 0)
            self.assertEqual(data["expected_case_count"], data["executed_case_count"])
            self.assertEqual(data["sensitive_marker_leaks"], 0)
            for case in data["executed_cases"]:
                self.assertEqual(case["status"], "passed")
                self.assertEqual(case["failures"], [])

    def test_w04_storage_xml_contains_executed_v08_to_v12_cases_and_zero_leaks(self):
        xml_path = PHI_DIR / "w04/storage.xml"
        self.assertTrue(xml_path.is_file(), "Missing validation/phi/w04/storage.xml")
        raw_xml = xml_path.read_text(encoding="utf-8")
        self.assertEqual(
            redaction.scan_sensitive_markers(raw_xml, FORBIDDEN_MARKERS),
            [],
            "Sensitive marker leaked in w04/storage.xml",
        )
        root = ET.fromstring(raw_xml)
        names = [tc.attrib.get("name", "") for tc in root.iter("testcase")]
        self.assertGreaterEqual(len(names), 5)
        for vid in ("V08", "V09", "V10", "V11", "V12"):
            self.assertTrue(
                any(vid in name for name in names),
                f"Missing {vid} testcase in w04/storage.xml",
            )
        for tc in root.iter("testcase"):
            self.assertEqual(list(tc.findall("failure")), [])
            self.assertEqual(list(tc.findall("error")), [])

    def test_w07_migration_and_fault_invariants_recorded(self):
        mig = json.loads((PHI_DIR / "w07/migration.json").read_text(encoding="utf-8"))
        self.assertEqual(mig["summary"]["verified_pragma_synchronous"], 2)
        self.assertEqual(mig["summary"]["verified_journal_mode"], "wal")
        self.assertTrue(mig["summary"]["index_db_schema_unchanged"])

        faults = json.loads((PHI_DIR / "w07/audit-storage.json").read_text(encoding="utf-8"))
        self.assertEqual(faults["summary"]["unacknowledged_approvals_returned"], 0)
        self.assertGreaterEqual(len(faults["summary"]["faults_proven_reached"]), 8)


if __name__ == "__main__":
    unittest.main()
