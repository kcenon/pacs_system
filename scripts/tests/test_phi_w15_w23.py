"""Coherence, sanitization, budget, and honesty tests for PHI Milestone 6 (W15-W23) evidence."""

from __future__ import annotations

import csv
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

EXPECTED_M6_ARTIFACTS = (
    "w15/archive.json",
    "w15/roundtrip.json",
    "w15/correlated.json",
    "w15/qido.json",
    "w16/builds.json",
    "w16/diagnostics.xml",
    "w16/concurrency.json",
    "w16/capacity.json",
    "w16/corpus.json",
    "w16/ci-map.json",
    "w17/change-ab.csv",
    "w17/change-bc.csv",
    "w17/audit-cost.csv",
    "w17/mixed-load.json",
    "w18/stop.json",
    "w18/rollback.json",
    "w18/pilot-decision.md",
    "w19/fields.csv",
    "w19/surfaces.csv",
    "w19/transfers.json",
    "w19/dimse-n.json",
    "w19/external.json",
    "w19/deid-review.md",
    "w22/full.json",
    "w22/gaps.csv",
    "w22/endurance.json",
    "w22/durability.json",
    "w22/peers.json",
    "w22/platforms.json",
    "w23/release-manifest.json",
    "w23/decision.md",
)


class PhiMilestone6EvidenceTests(unittest.TestCase):
    def test_all_m6_artifacts_exist_and_are_sanitized(self) -> None:
        self.assertEqual(len(EXPECTED_M6_ARTIFACTS), 31)
        for rel in EXPECTED_M6_ARTIFACTS:
            path = PHI_DIR / rel
            self.assertTrue(path.is_file(), f"Missing Milestone 6 artifact: {rel}")
            raw = path.read_text(encoding="utf-8")
            self.assertGreater(len(raw.strip()), 0, f"Empty artifact: {rel}")
            leaks = scan_sensitive_markers(raw, FORBIDDEN_MARKERS)
            self.assertEqual(leaks, [], f"Sensitive marker leak in {rel}: {leaks}")
            self.assertNotIn("/Users/", raw, f"Host path leak in {rel}")
            self.assertNotIn("/home/", raw, f"Host path leak in {rel}")

    def test_w16_runtime_limits_sanitizers_corpus_and_ci_map(self) -> None:
        for rel, vid in (
            ("w16/builds.json", "V54"),
            ("w16/concurrency.json", "V56"),
            ("w16/capacity.json", "V57"),
            ("w16/corpus.json", "V58"),
            ("w16/ci-map.json", "V59"),
        ):
            data = json.loads((PHI_DIR / rel).read_text(encoding="utf-8"))
            self.assertEqual(data["work_item"], "W16")
            self.assertEqual(data["verification_id"], vid)
            self.assertEqual(data["status"], "passed")
            self.assertTrue(data["synthetic_only"])
            self.assertEqual(data["sensitive_marker_leaks"], 0)

        diag_root = ET.fromstring((PHI_DIR / "w16/diagnostics.xml").read_text(encoding="utf-8"))
        suite = diag_root.find("testsuite")
        self.assertIsNotNone(suite)
        self.assertEqual(suite.attrib["failures"], "0")
        self.assertEqual(suite.attrib["errors"], "0")
        props = {p.attrib["name"]: p.attrib["value"] for p in suite.findall("./properties/property")}
        self.assertEqual(props["verification_id"], "V55")
        self.assertEqual(props["local_asan_ubsan_probe"], "passed")
        self.assertEqual(props["local_tsan_probe"], "passed")

        ci_map = json.loads((PHI_DIR / "w16/ci-map.json").read_text(encoding="utf-8"))
        salus_rows = [r for r in ci_map["required_check_mapping"] if r["domain"] == "external_salus_client_ci"]
        self.assertEqual(len(salus_rows), 1)
        self.assertEqual(salus_rows[0]["status"], "blocked")

    def test_w17_paired_benchmarks_audit_scaling_mixed_load_and_default_profile(self) -> None:
        with (PHI_DIR / "w17/change-ab.csv").open(encoding="utf-8", newline="") as f:
            ab_rows = list(csv.DictReader(f))
        self.assertGreaterEqual(len(ab_rows), 7)
        counts_rows = [r for r in ab_rows if r["operation"] == "dashboard_counts"]
        self.assertEqual(len(counts_rows), 1)
        self.assertEqual(counts_rows[0]["b_rows_transferred"], "0")
        for row in ab_rows:
            self.assertEqual(row["b_meets_absolute_budget"], "true", f"Baseline B budget failure: {row}")

        with (PHI_DIR / "w17/change-bc.csv").open(encoding="utf-8", newline="") as f:
            bc_rows = list(csv.DictReader(f))
        self.assertEqual(len(bc_rows), len(ab_rows))
        self.assertEqual({int(r["page_size"]) for r in bc_rows if r["operation"] == "patient_list"}, {1, 20, 100})
        self.assertEqual({int(r["concurrency"]) for r in bc_rows}, {1, 4, 16})
        for row in bc_rows:
            self.assertEqual(row["paired_repetitions"], "6")
            self.assertEqual(row["extra_patient_name_copies"], "0")
            self.assertEqual(row["compile_time_rejections"], "8")
            self.assertEqual(row["content_parity_verified"], "true")

        with (PHI_DIR / "w17/audit-cost.csv").open(encoding="utf-8", newline="") as f:
            audit_rows = list(csv.DictReader(f))
        pacs_audit = [r for r in audit_rows if r["component"] == "pacs_server_approval_full_sync"]
        self.assertEqual({int(r["prior_events"]) for r in pacs_audit}, {0, 100, 1000, 3000})
        self.assertTrue(any(r["rotation_tested"] == "true" and r["restart_tested"] == "true" for r in pacs_audit))
        for r in pacs_audit:
            self.assertEqual(r["cardinality_preserved"], "true")
            self.assertEqual(r["status"], "passed")
        salus_audit = [r for r in audit_rows if r["component"] == "salus_local_reveal_audit"]
        self.assertEqual(len(salus_audit), 1)
        self.assertEqual(salus_audit[0]["status"], "blocked_external_salus")

        mixed = json.loads((PHI_DIR / "w17/mixed-load.json").read_text(encoding="utf-8"))
        self.assertEqual(mixed["status"], "passed")
        self.assertEqual(mixed["metrics"]["errors"], 0)
        self.assertTrue(mixed["metrics"]["file_index_audit_agreement"])

        # Default runtime profile MUST remain disabled with baseline_b default
        cfg = (ROOT / "include/kcenon/pacs/web/rest_config.h").read_text(encoding="utf-8")
        self.assertIn("bool enabled{false};", cfg)
        self.assertIn("protected_read_implementation_profile::baseline_b", cfg)

    def test_w18_stop_rollback_and_pilot_decision(self) -> None:
        stop = json.loads((PHI_DIR / "w18/stop.json").read_text(encoding="utf-8"))
        self.assertEqual(stop["status"], "passed")
        self.assertEqual(stop["invariants"]["unauthorized_disclosures_during_activation_and_stop"], 0)
        self.assertTrue(stop["invariants"]["interrupted_post_approval_attempt_traceable_as_not_sent"])

        rollback = json.loads((PHI_DIR / "w18/rollback.json").read_text(encoding="utf-8"))
        self.assertEqual(rollback["status"], "passed")
        self.assertEqual(rollback["invariants"]["evidence_loss"], 0)
        self.assertEqual(rollback["invariants"]["duplicate_transmissions"], 0)
        transitions = {r["transition"] for r in rollback["rehearsals"]}
        self.assertEqual(transitions, {"B -> closed -> restored B", "C -> verified B"})

        pilot_md = (PHI_DIR / "w18/pilot-decision.md").read_text(encoding="utf-8")
        self.assertIn("grants no production, clinical, or regulatory approval", pilot_md)

    def test_w19_expansion_matrices_and_closed_unverified_surfaces(self) -> None:
        with (PHI_DIR / "w19/fields.csv").open(encoding="utf-8", newline="") as f:
            fields = list(csv.DictReader(f))
        self.assertGreaterEqual(len(fields), 9)
        self.assertTrue(all(r["default_if_unknown"] == "closed" for r in fields))

        with (PHI_DIR / "w19/surfaces.csv").open(encoding="utf-8", newline="") as f:
            surfaces = list(csv.DictReader(f))
        self.assertGreaterEqual(len(surfaces), 10)

        for rel in ("w19/transfers.json", "w19/dimse-n.json", "w19/external.json"):
            data = json.loads((PHI_DIR / rel).read_text(encoding="utf-8"))
            self.assertEqual(data["status"], "blocked", f"Unverified W19 peer expansion must stay blocked: {rel}")

        deid_md = (PHI_DIR / "w19/deid-review.md").read_text(encoding="utf-8")
        self.assertIn("BLOCKED", deid_md)
        self.assertIn("burned-in pixels", deid_md.lower())

    def test_w15_salus_and_browser_roundtrip_evidence(self) -> None:
        w15_meta = (
            ("w15/archive.json", "V50"),
            ("w15/roundtrip.json", "V51"),
            ("w15/correlated.json", "V52"),
            ("w15/qido.json", "V53"),
        )
        loaded: dict[str, dict] = {}
        for rel, vid in w15_meta:
            raw = (PHI_DIR / rel).read_text(encoding="utf-8")
            for pid in ("TEST-001", "TEST-002", "TEST-003", "TEST-DEL"):
                self.assertNotIn(pid, raw, f"Raw synthetic PatientID leaked in {rel}")
            data = json.loads(raw)
            self.assertEqual(data["work_item"], "W15")
            self.assertEqual(data["verification_id"], vid)
            self.assertEqual(data["status"], "passed")
            self.assertTrue(data["synthetic_only"])
            self.assertEqual(data["sensitive_marker_leaks"], 0)
            loaded[rel] = data

        # V50: per-configuration empty isolated archives (3 patients, 4 studies, 8 instances)
        arch = loaded["w15/archive.json"]
        self.assertEqual(arch["pacs_local_separate_process_verification"]["patients"], 3)
        self.assertEqual(arch["pacs_local_separate_process_verification"]["studies"], 4)
        self.assertEqual(arch["pacs_local_separate_process_verification"]["instances"], 8)
        self.assertTrue(arch["pacs_local_separate_process_verification"]["pixel_and_preamble_match"])
        for cname in ("salus_http_client", "salus_stdlib_dicom", "salus_experimental_linked"):
            carch = arch["client_archives"][cname]
            self.assertEqual(carch["status"], "passed")
            ver = carch["separate_process_verification"]
            self.assertEqual((ver["patients"], ver["studies"], ver["instances"]), (3, 4, 8))
            self.assertTrue(ver["all_match"])
        self.assertEqual(arch["client_archives"]["salus_stdlib_dicom"]["separate_process_verification"]["salus_dicom_read_part10_count"], 8)
        self.assertEqual(arch["client_archives"]["salus_experimental_linked"]["separate_process_verification"]["salus_dicom_read_part10_count"], 8)

        # V51: browser + standard clients + separately reported experimental linked client
        rt = loaded["w15/roundtrip.json"]
        self.assertEqual(rt["client_matrix"]["browser_baseline_b"]["status"], "passed")
        self.assertEqual(rt["client_matrix"]["browser_candidate_c"]["status"], "passed")
        self.assertTrue(rt["browser_equivalence"]["w03_matrix_parity_verified"])
        for cname in ("salus_http_client", "salus_stdlib_dicom"):
            self.assertNotIn("salus_experimental_linked", rt["client_matrix"])
            for prof in ("baseline_b", "candidate_c"):
                p = rt["client_matrix"][cname]["profiles"][prof]
                self.assertEqual(p["status"], "passed")
                self.assertEqual(p["executed_count"], 50)
                self.assertTrue(p["row_field_total_parity_with_w03"])
        exp_rt = rt["experimental_linked_client"]["salus_experimental_linked"]
        for prof in ("baseline_b", "candidate_c"):
            self.assertEqual(exp_rt["profiles"][prof]["status"], "passed")
            self.assertEqual(exp_rt["profiles"][prof]["executed_count"], 50)

        # V52: T049-T064 correlated server vs Salus failure invariants
        corr = loaded["w15/correlated.json"]
        self.assertEqual(corr["pacs_and_browser_correlation"]["server_failure_protected_bytes"], 0)
        self.assertEqual(corr["pacs_and_browser_correlation"]["browser_failure_final_disclosures"], 0)
        self.assertEqual(corr["salus_local_reveal_correlation"]["server_failure_protected_bytes"], 0)
        self.assertEqual(corr["salus_local_reveal_correlation"]["salus_failure_final_disclosures"], 0)
        for container, cname in (
            (corr["salus_local_reveal_correlation"]["standard_clients"], "salus_http_client"),
            (corr["salus_local_reveal_correlation"]["standard_clients"], "salus_stdlib_dicom"),
            (corr["experimental_linked_client"], "salus_experimental_linked"),
        ):
            for prof in ("baseline_b", "candidate_c"):
                p = container[cname]["profiles"][prof]
                self.assertEqual(p["status"], "passed")
                self.assertEqual(p["executed_count"], 16)
                self.assertEqual(p["server_failure_protected_bytes"], 0)
                self.assertEqual(p["client_failure_final_disclosures"], 0)
                self.assertTrue(p["server_approval_preserved_on_local_reveal_failure"])

        # V53: QIDO-RS route closure verified end-to-end across all 3 Salus clients
        qido = loaded["w15/qido.json"]
        self.assertEqual(qido["pacs_direct_qido_pilot_closure"]["http_status"], 403)
        self.assertEqual(qido["pacs_direct_qido_pilot_closure"]["error_code"], "ROUTE_CLOSED")
        self.assertEqual(qido["pacs_direct_qido_pilot_closure"]["protected_bytes"], 0)
        for container, cname in (
            (qido["salus_client_qido_probes"], "salus_http_client"),
            (qido["salus_client_qido_probes"], "salus_stdlib_dicom"),
            (qido["experimental_linked_client"], "salus_experimental_linked"),
        ):
            for prof in ("baseline_b", "candidate_c"):
                routes = container[cname]["profiles"][prof]["routes"]
                self.assertEqual(len(routes), 5)
                self.assertTrue(all(r["http_status"] == 403 and r["route_closed"] and r["protected_bytes"] == 0 for r in routes))

    def test_honest_blocked_evidence_for_w22_and_w23(self) -> None:
        # W22 full readiness, 24h endurance, power loss, external peers, and full platforms must stay blocked
        for rel in ("w22/full.json", "w22/endurance.json", "w22/durability.json", "w22/peers.json", "w22/platforms.json"):
            data = json.loads((PHI_DIR / rel).read_text(encoding="utf-8"))
            self.assertEqual(data["status"], "blocked", f"{rel} must be recorded as blocked")

        # W22 gaps.csv must enumerate exact D01..D39 without double counting
        with (PHI_DIR / "w22/gaps.csv").open(encoding="utf-8", newline="") as f:
            gaps = list(csv.DictReader(f))
        ids = [r["declaration_id"] for r in gaps]
        expected_ids = [f"D{i:02d}" for i in range(1, 40)]
        self.assertEqual(ids, expected_ids)
        cats = [r["category"] for r in gaps]
        self.assertEqual(cats.count("unverified_support_declaration"), 20)
        self.assertEqual(cats.count("unmapped_discovery_area"), 4)
        self.assertEqual(cats.count("baseline_coverage_gap"), 15)

        # W23 release manifest and decision must remain ON HOLD / needs-manual-review with zero auto sign-off
        manifest = json.loads((PHI_DIR / "w23/release-manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["status"], "blocked")
        self.assertTrue(manifest["release_hold"])
        self.assertTrue(manifest["manual_review_required"])
        self.assertFalse(manifest["automatic_signoff"])
        self.assertEqual([w["id"] for w in manifest["work_item_index"]], [f"W{i:02d}" for i in range(1, 24)])
        units = manifest["distinct_unit_counts_do_not_sum"]
        self.assertEqual(units["phi_verification_groups"], 86)
        self.assertEqual(units["w03_synthetic_expectations"], 64)
        self.assertEqual(units["w22_baseline_coverage_declarations"], 39)

        decision_md = (PHI_DIR / "w23/decision.md").read_text(encoding="utf-8")
        self.assertIn("ON HOLD", decision_md)
        self.assertIn("needs-manual-review", decision_md)
        self.assertIn("No automatic clinical, regulatory, or product release sign-off", decision_md)


if __name__ == "__main__":
    unittest.main()
