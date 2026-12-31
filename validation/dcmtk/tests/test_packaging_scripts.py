"""Unit tests for #1327 packaging verification helpers."""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))

import verify_build_options  # noqa: E402
import verify_native_cli_dcmtk  # noqa: E402


class BuildOptionsTests(unittest.TestCase):
    def _sample_ctest(self, total: int, web: int, dsig: int) -> dict[str, object]:
        tests = []
        for idx in range(web):
            tests.append({"name": f"web_case_{idx}", "command": ["/tmp/build/bin/web_tests"]})
        for idx in range(dsig):
            tests.append({"name": f"DigitalSignature: case_{idx}", "command": ["/tmp/build/bin/security_tests"]})
        remaining = max(0, total - web - dsig)
        for idx in range(remaining):
            tests.append({"name": f"core_case_{idx}", "command": ["/tmp/build/bin/core_tests"]})
        return {"tests": tests}

    def test_parse_and_discovery_diff_pass(self) -> None:
        minimal = verify_build_options.parse_ctest_json(self._sample_ctest(100, 0, 0))
        codecs = verify_build_options.parse_ctest_json(self._sample_ctest(100, 0, 0))
        full = verify_build_options.parse_ctest_json(self._sample_ctest(140, 25, 8))

        diff = verify_build_options.evaluate_discovery_diff({
            "minimal-storage": {"ctest_exit_code": 0, "discovery": minimal},
            "codecs-no-tls-no-rest": {"ctest_exit_code": 0, "discovery": codecs},
            "full-codecs-tls-rest": {"ctest_exit_code": 0, "discovery": full},
        })
        self.assertTrue(diff["passed"], diff)
        self.assertEqual(diff["errors"], [])

    def test_discovery_diff_rejects_leaked_or_missing_suites(self) -> None:
        minimal_with_web = verify_build_options.parse_ctest_json(self._sample_ctest(100, 2, 0))
        codecs = verify_build_options.parse_ctest_json(self._sample_ctest(100, 0, 0))
        full_missing_sig = verify_build_options.parse_ctest_json(self._sample_ctest(95, 10, 0))

        diff = verify_build_options.evaluate_discovery_diff({
            "minimal-storage": {"ctest_exit_code": 0, "discovery": minimal_with_web},
            "codecs-no-tls-no-rest": {"ctest_exit_code": 0, "discovery": codecs},
            "full-codecs-tls-rest": {"ctest_exit_code": 0, "discovery": full_missing_sig},
        })
        self.assertFalse(diff["passed"])
        joined = "\n".join(diff["errors"])
        self.assertIn("minimal-storage unexpectedly registered 2 web_tests", joined)
        self.assertIn("zero digital signature tests", joined)
        self.assertIn("did not exceed minimal-storage", joined)


class NativeCliPeerTests(unittest.TestCase):
    def test_platform_properties_and_compose_loopback(self) -> None:
        lock = json.loads((ROOT / "validation" / "dcmtk" / "lock.json").read_text(encoding="utf-8"))
        props = verify_native_cli_dcmtk.collect_platform_properties("dcmtk-docker", lock)
        self.assertEqual(props["peer_revision"], lock["revision"])
        self.assertEqual(props["peer_mode"], "dcmtk-docker")
        self.assertIn("diagnostic_tools", props)
        for tool in verify_native_cli_dcmtk.DIAGNOSTIC_TOOLS:
            entry = props["diagnostic_tools"][tool]
            self.assertIn(entry["classification"], ("available", "platform_property_unavailable"))

        cfg = verify_native_cli_dcmtk.dcmtk_compose_config("pacs-native-cli-peer:test", 12345, 12346)
        self.assertEqual(cfg["services"]["pacs-server"]["ports"], ["127.0.0.1:12345:11112"])
        self.assertEqual(cfg["services"]["mwl-server"]["ports"], ["127.0.0.1:12346:11112"])

    def test_resolve_binary_windows_and_posix(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp)
            posix_bin = bin_dir / "echo_scu"
            win_bin = bin_dir / "store_scu.exe"
            posix_bin.write_text("", encoding="utf-8")
            win_bin.write_text("", encoding="utf-8")
            self.assertEqual(verify_native_cli_dcmtk.resolve_binary(bin_dir, "echo_scu", "Linux"), posix_bin)
            self.assertEqual(verify_native_cli_dcmtk.resolve_binary(bin_dir, "store_scu", "Windows"), win_bin)


if __name__ == "__main__":
    unittest.main()
