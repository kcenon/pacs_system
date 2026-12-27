"""Coherence, sanitization, and contract tests for PHI Milestone 5 (W06, W12) evidence."""

from __future__ import annotations

import json
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PHI_DIR = ROOT / "validation/phi"
WEB_PHI_TESTS = ROOT / "web/tests/phi"
sys.path.insert(0, str(ROOT / "validation/dcmtk"))
from redaction import scan_sensitive_markers  # noqa: E402

FORBIDDEN_MARKERS = (
    "SAMPLE^A",
    "SAMPLE^B",
    "합성^시험",
    "SYNTHETIC-SECRET-TOKEN",
    "Bearer ",
)

EXPECTED_M5_JSON = {
    "w06/dashboard.json": ("W06", "V16", "kcenon/pacs_system#1392"),
    "w06/clients.json": ("W06", "V17", "kcenon/pacs_system#1392"),
    "w12/browser.json": ("W12", "V37", "kcenon/pacs_system#1398"),
    "w12/session.json": ("W12", "V38", "kcenon/pacs_system#1398"),
    "w12/browser-state.json": ("W12", "V39", "kcenon/pacs_system#1398"),
    "w12/playwright.json": ("W12", "V40", "kcenon/pacs_system#1398"),
}


class PhiMilestone5EvidenceTests(unittest.TestCase):
    def test_all_w06_w12_json_evidence_artifacts_are_valid_and_sanitized(self) -> None:
        for rel, (work_item, vid, issue_ref) in EXPECTED_M5_JSON.items():
            path = PHI_DIR / rel
            self.assertTrue(path.is_file(), f"Missing Milestone 5 evidence artifact: {rel}")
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
            self.assertGreaterEqual(data["executed_case_count"], 2)
            self.assertEqual(data["executed_case_count"], data["expected_case_count"])
            profiles = {c["profile"] for c in data["executed_cases"]}
            self.assertEqual(profiles, {"baseline_b", "candidate_c"})
            for case in data["executed_cases"]:
                self.assertEqual(case["status"], "passed", f"Failed case in {rel}: {case}")
                self.assertEqual(case["retries"], 0, f"Unexpected retry in {rel}: {case}")

    def test_w06_dashboard_and_client_contracts(self) -> None:
        dash = json.loads((PHI_DIR / "w06/dashboard.json").read_text(encoding="utf-8"))["summary"]
        self.assertEqual(dash["patient_rows_fetched_by_dashboard"], 0)
        self.assertEqual(dash["study_rows_fetched_by_dashboard"], 0)
        self.assertTrue(dash["unavailable_count_never_displayed_as_zero"])
        self.assertTrue(dash["unsupported_server_stops_at_capabilities_with_zero_fallback"])

        clients = json.loads((PHI_DIR / "w06/clients.json").read_text(encoding="utf-8"))["summary"]
        self.assertTrue(clients["detail_fetched_separately_by_session_patient_ref"])
        self.assertTrue(clients["u2_omitted_patient_name_never_disclosed"])
        self.assertTrue(clients["reauthorized_selection_shows_zero_details_after_denial"])
        self.assertTrue(clients["unverified_study_and_series_child_requests_suppressed"])
        self.assertTrue(clients["no_legacy_v1_fallback_on_contract_mismatch"])

    def test_w12_session_state_and_playwright_stability_invariants(self) -> None:
        session = json.loads((PHI_DIR / "w12/session.json").read_text(encoding="utf-8"))["summary"]
        self.assertTrue(session["manual_logout_clears_token_cache_selection_and_search"])
        self.assertTrue(session["revocation_and_expiry_401_unified_with_logout"])
        self.assertTrue(session["forbidden_403_removes_affected_data_and_preserves_session"])
        self.assertTrue(session["delayed_old_200_response_discarded_after_account_replacement"])
        self.assertTrue(session["delayed_old_401_ignored_and_new_session_survives"])
        self.assertEqual(session["leaked_prior_user_rows"], 0)

        state = json.loads((PHI_DIR / "w12/browser-state.json").read_text(encoding="utf-8"))["summary"]
        self.assertTrue(state["history_navigation_and_reload_resurrection_prevented"])
        self.assertTrue(state["multi_tab_session_isolation_verified"])
        self.assertTrue(state["offline_recovery_verified_without_numeric_zero"])
        self.assertTrue(state["http_cache_control_no_store_verified"])
        self.assertTrue(state["browser_cache_storage_empty"])
        self.assertEqual(state["runtime_log_and_report_sensitive_marker_leaks"], 0)

        pw = json.loads((PHI_DIR / "w12/playwright.json").read_text(encoding="utf-8"))["summary"]
        for key in ("baseline_b_stats", "candidate_c_stats"):
            st = pw[key]
            self.assertGreaterEqual(st["executed"], 10)
            self.assertEqual(st["unexpected"], 0)
            self.assertEqual(st["skipped"], 0)
            self.assertEqual(st["flaky"], 0)
            self.assertEqual(st["retries"], 0)
            self.assertEqual(st["global_errors"], 0)
        self.assertTrue(pw["keyboard_navigation_verified"])
        self.assertTrue(pw["logical_reading_order_verified"])
        self.assertTrue(pw["accessibility_tree_aria_snapshot_verified"])

    def test_phi_playwright_specs_use_real_server_and_explicit_tags(self) -> None:
        specs = sorted(WEB_PHI_TESTS.glob("*.spec.ts"))
        self.assertGreaterEqual(len(specs), 2)
        forbidden = re.compile(r"\.route\(|routeFromHAR|\.unroute\(|fulfill\(|mock", re.IGNORECASE)
        for path in [*specs, WEB_PHI_TESTS / "phi_support.ts", WEB_PHI_TESTS / "playwright.phi.config.ts"]:
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(forbidden.search(text), f"Forbidden browser interception in {path.name}")
        for spec in specs:
            text = spec.read_text(encoding="utf-8")
            tests = re.findall(r"\btest\(", text)
            tagged = re.findall(r"tag: '@(positive|negative)'", text)
            self.assertGreaterEqual(len(tests), 1)
            self.assertEqual(len(tests), len(tagged), f"Every test in {spec.name} must declare @positive/@negative")

    def test_e2e_support_removed_default_admin_token(self) -> None:
        support_text = (ROOT / "web/tests/e2e/support.ts").read_text(encoding="utf-8")
        self.assertNotIn("token: string = tokens.admin", support_text)


if __name__ == "__main__":
    unittest.main()
