"""Unit checks for cloud storage peers, SigV4/SharedKey signers, compose topology, and features.json."""
import ast
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[3]
PEERS = ROOT / "validation/peers/storage"
sys.path.insert(0, str(ROOT / "validation/dcmtk"))
sys.path.insert(0, str(PEERS))

import cloud_probe
from report import validate_manifest


class CloudPeerIndependenceTests(unittest.TestCase):
    def test_cloud_probe_uses_stdlib_only_and_no_pacs_code(self):
        stdlib = set(sys.stdlib_module_names)
        for path in sorted(PEERS.glob("*.py")):
            text = path.read_text(encoding="utf-8")
            tree = ast.parse(text)
            modules = set()
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    modules |= {alias.name.split(".")[0] for alias in node.names}
                elif isinstance(node, ast.ImportFrom):
                    modules.add((node.module or "").split(".")[0])
            self.assertLessEqual(
                modules,
                stdlib,
                f"{path.name} imported non-stdlib modules: {modules - stdlib}",
            )
            for forbidden in (
                "pacs_server",
                "kcenon::",
                "include/kcenon",
                "import pacs",
                "from pacs",
            ):
                self.assertNotIn(
                    forbidden,
                    text,
                    f"{path.name} references forbidden PACS identifier {forbidden!r}",
                )


class SigningAndFixtureTests(unittest.TestCase):
    def test_s3_sigv4_signature_is_deterministic_and_sorted(self):
        client = cloud_probe.S3SigV4Client(
            "http://127.0.0.1:17070", "us-east-1", "pacsaccesskey", "pacssecretkey"
        )
        headers = client.sign_headers(
            "PUT",
            "/pacs-cloud-sdk-bucket/1.2.3/1.2.3.4.dcm",
            query="",
            headers={"Content-Type": "application/dicom"},
            payload=b"hello-dicom",
            amz_date="20261231T010203Z",
        )
        self.assertEqual(headers["x-amz-date"], "20261231T010203Z")
        self.assertIn(
            "Credential=pacsaccesskey/20261231/us-east-1/s3/aws4_request",
            headers["Authorization"],
        )
        self.assertIn(
            "SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date",
            headers["Authorization"],
        )
        again = client.sign_headers(
            "PUT",
            "/pacs-cloud-sdk-bucket/1.2.3/1.2.3.4.dcm",
            query="",
            headers={"Content-Type": "application/dicom"},
            payload=b"hello-dicom",
            amz_date="20261231T010203Z",
        )
        self.assertEqual(headers["Authorization"], again["Authorization"])

    def test_azure_shared_key_signature_follows_azurite_rules(self):
        client = cloud_probe.AzureSharedKeyClient(
            "http://127.0.0.1:10000/devstoreaccount1",
            "devstoreaccount1",
            cloud_probe.DEFAULT_AZURE_KEY,
        )
        # Empty PUT (?restype=container) uses empty Content-Length line.
        h_empty = client.sign_headers(
            "PUT",
            "/devstoreaccount1/pacs-cloud-sdk-container",
            query={"restype": "container"},
            headers={},
            payload_len=0,
            ms_date="Wed, 31 Dec 2026 01:02:03 GMT",
        )
        self.assertTrue(h_empty["Authorization"].startswith("SharedKey devstoreaccount1:"))
        self.assertEqual(h_empty["x-ms-version"], "2021-08-06")

        h_body = client.sign_headers(
            "PUT",
            "/devstoreaccount1/pacs-cloud-sdk-container/test.dcm",
            query=None,
            headers={"x-ms-blob-type": "BlockBlob", "Content-Type": "application/dicom"},
            payload_len=11,
            ms_date="Wed, 31 Dec 2026 01:02:03 GMT",
        )
        self.assertNotEqual(h_empty["Authorization"], h_body["Authorization"])

    def test_minimal_dicom_builder_writes_part10_magic_and_uids(self):
        blob = cloud_probe.build_minimal_dicom_bytes(
            "1.2.3.10", "1.2.3.10.1", "1.2.3.10.1.1", "PAT_CLOUD", "CLOUD^SEED"
        )
        self.assertEqual(blob[:128], b"\x00" * 128)
        self.assertEqual(blob[128:132], b"DICM")
        self.assertIn(b"PAT_CLOUD", blob)
        self.assertIn(b"1.2.3.10.1.1", blob)


class CloudComposeAndManifestTests(unittest.TestCase):
    def test_compose_uses_pinned_images_loopback_ports_and_named_volumes(self):
        text = (PEERS / "compose.yaml").read_text(encoding="utf-8")
        self.assertIn("image: versity/versitygw:v1.12.0", text)
        self.assertIn("image: mcr.microsoft.com/azure-storage/azurite:3.38.0", text)
        self.assertNotIn(":latest", text)
        self.assertIn("127.0.0.1:${PACS_S3_PORT:-17070}:7070", text)
        self.assertIn("127.0.0.1:${PACS_AZURITE_PORT:-10000}:10000", text)
        self.assertIn("healthcheck:", text)
        self.assertIn("s3-data:/tmp/vgw/data", text)
        self.assertIn("s3-meta:/tmp/vgw/meta", text)
        self.assertIn("azurite-data:/data", text)
        self.assertNotIn(":./", text)

    def test_features_json_records_phase1_and_keeps_phase2_blocker(self):
        manifest = json.loads(
            (ROOT / "validation/dcmtk/features.json").read_text(encoding="utf-8")
        )
        validate_manifest(manifest)
        cloud = next(f for f in manifest["features"] if f["id"] == "cloud")
        self.assertEqual(cloud["components"], ["component.storage_tests"])
        self.assertEqual(len(cloud["gaps"]), 1)
        self.assertIn("Phase 1", cloud["gaps"][0])
        self.assertIn("Real AWS S3 and Azure Blob provider accounts", cloud["gaps"][0])

        reqs = {
            r["case_id"]: r
            for r in manifest["support_requirements"]
            if r["feature_id"] == "cloud"
        }
        self.assertEqual(reqs["requirement.cloud.positive"]["assignment_status"], "unverified")
        self.assertEqual(reqs["requirement.cloud.negative"]["assignment_status"], "unverified")

        history = [entry for entry in manifest["scope_history"] if entry["issue"] == 1324]
        self.assertEqual(len(history), 1)
        self.assertIn("cloud", history[0]["previous_gaps"])


if __name__ == "__main__":
    unittest.main()
