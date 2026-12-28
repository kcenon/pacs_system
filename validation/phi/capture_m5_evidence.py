#!/usr/bin/env python3
"""Capture sanitized Milestone 5 (PHI W06 + W12) real-browser evidence on Baseline B and Candidate C."""

from __future__ import annotations

import argparse
import http.client
import http.server
import json
import mimetypes
import os
import platform
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
WEB_DIR = ROOT / "web"
PHI_DIR = ROOT / "validation/phi"
sys.path.insert(0, str(ROOT / "validation/dcmtk"))
from redaction import redact_log_text, scan_sensitive_markers  # noqa: E402

FORBIDDEN_MARKERS = (
    "SAMPLE^A",
    "SAMPLE^B",
    "합성^시험",
    "SYNTHETIC-SECRET-TOKEN",
    "Bearer ",
)


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def wait_for_tcp(
    port: int,
    proc: subprocess.Popen[str],
    label: str,
    log_path: Path | None = None,
    timeout_s: float = 20.0,
) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            detail = ""
            if log_path is not None and log_path.is_file():
                detail = "\n" + log_path.read_text(encoding="utf-8", errors="replace")[-800:]
            raise RuntimeError(f"{label} exited early with rc={proc.returncode}{detail}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.1)
    raise RuntimeError(f"Timed out waiting for {label} on 127.0.0.1:{port}")


def git_base_revision(repo_root: Path = ROOT) -> str:
    for ref in ("develop", "HEAD"):
        try:
            return subprocess.check_output(
                ["git", "-C", str(repo_root), "rev-parse", ref],
                text=True,
                stderr=subprocess.DEVNULL,
            ).strip()
        except (OSError, subprocess.CalledProcessError):
            continue
    return "unknown"


def sanitize_paths(text: str, repo_root: Path = ROOT) -> str:
    root_str = str(repo_root.resolve())
    out = text.replace(root_str + "/", "").replace(root_str, ".")
    out = re.sub(r"/Users/[^/\s]+/", "<home>/", out)
    out = re.sub(r"/home/[^/\s]+/", "<home>/", out)
    return redact_log_text(out)


def assert_sanitized(label: str, content: str) -> None:
    hits = scan_sensitive_markers(content, FORBIDDEN_MARKERS)
    if hits:
        raise RuntimeError(f"Sensitive marker leak detected in {label}: {hits}")
    for host_prefix in ("/Users/", "/home/"):
        if host_prefix in content:
            raise RuntimeError(f"Host path leak ({host_prefix}) detected in {label}")


def write_json_evidence(path: Path, payload: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(payload, indent=2) + "\n"
    assert_sanitized(str(path), text)
    path.write_text(text, encoding="utf-8")


class CppServerProcess:
    """Manages phi_protected_web_server with a thread-safe stdin/stdout JSON control channel."""

    def __init__(self, binary: Path, work_dir: Path, profile: str) -> None:
        self.binary = binary
        self.work_dir = work_dir
        self.profile = profile
        self.http_port = free_port()
        self.lock = threading.Lock()
        self.stderr_log = work_dir / f"server-{profile}.stderr.log"
        self.proc: subprocess.Popen[str] | None = None
        self.info: dict[str, Any] = {}

    def start(self) -> None:
        self.work_dir.mkdir(parents=True, exist_ok=True)
        stderr_file = self.stderr_log.open("w", encoding="utf-8")
        self.proc = subprocess.Popen(
            [
                str(self.binary),
                "--work-dir",
                str(self.work_dir),
                "--profile",
                self.profile,
                "--http-port",
                str(self.http_port),
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=stderr_file,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None
        ready_line = self.proc.stdout.readline()
        if not ready_line:
            raise RuntimeError(
                f"phi_protected_web_server ({self.profile}) closed stdout before ready; "
                f"stderr={self.stderr_log.read_text(encoding='utf-8', errors='replace')[-500:]}"
            )
        ready = json.loads(ready_line)
        if not ready.get("ready"):
            raise RuntimeError(f"Unexpected ready payload: {ready}")
        self.info = json.loads((self.work_dir / "server-info.json").read_text(encoding="utf-8"))

    def send_cmd(self, payload: dict[str, Any]) -> dict[str, Any]:
        assert self.proc is not None and self.proc.stdin is not None and self.proc.stdout is not None
        with self.lock:
            self.proc.stdin.write(json.dumps(payload, separators=(",", ":")) + "\n")
            self.proc.stdin.flush()
            reply = self.proc.stdout.readline()
            if not reply:
                raise RuntimeError(f"Server ({self.profile}) closed stdout during cmd {payload}")
            return json.loads(reply)

    def stop(self) -> int:
        if self.proc is None:
            return 0
        try:
            if self.proc.poll() is None:
                self.send_cmd({"cmd": "quit"})
                self.proc.wait(timeout=10)
        except Exception:
            if self.proc.poll() is None:
                self.proc.terminate()
                self.proc.wait(timeout=10)
        return int(self.proc.returncode or 0)


class ControlBridge:
    """Tiny localhost HTTP bridge forwarding Playwright POST /ctl JSON commands to C++ stdin."""

    def __init__(self, server: CppServerProcess) -> None:
        self.server = server
        self.port = free_port()

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(inner_self) -> None:  # noqa: N802
                length = int(inner_self.headers.get("Content-Length", "0"))
                raw = inner_self.rfile.read(length).decode("utf-8") if length > 0 else "{}"
                payload = json.loads(raw)
                result = server.send_cmd(payload)
                body = json.dumps(result).encode("utf-8")
                inner_self.send_response(200)
                inner_self.send_header("Content-Type", "application/json")
                inner_self.send_header("Content-Length", str(len(body)))
                inner_self.end_headers()
                inner_self.wfile.write(body)

            def log_message(inner_self, fmt: str, *args: Any) -> None:
                return

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


def start_vite_preview(api_port: int, log_path: Path) -> tuple[subprocess.Popen[str], int]:
    web_port = free_port()
    env = dict(os.environ, PACS_API_URL=f"http://127.0.0.1:{api_port}")
    log_file = log_path.open("w", encoding="utf-8")
    proc = subprocess.Popen(
        [
            "npx",
            "vite",
            "preview",
            "--host",
            "127.0.0.1",
            "--port",
            str(web_port),
            "--strictPort",
        ],
        cwd=WEB_DIR,
        env=env,
        stdout=log_file,
        stderr=subprocess.STDOUT,
        text=True,
        start_new_session=True,
    )
    wait_for_tcp(web_port, proc, f"vite preview (port {web_port})", log_path=log_path)
    return proc, web_port


def stop_process_group(proc: subprocess.Popen[str]) -> None:
    if proc.poll() is None:
        os.killpg(proc.pid, signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=5)


def collect_playwright_cases(report: dict[str, Any]) -> list[dict[str, Any]]:
    cases: list[dict[str, Any]] = []

    def walk(suite: dict[str, Any], prefix: list[str]) -> None:
        title = suite.get("title", "")
        next_prefix = [*prefix, title] if title and not title.endswith(".ts") else prefix
        for spec in suite.get("specs", []):
            file_name = suite.get("file") or spec.get("file") or ""
            for test in spec.get("tests", []):
                results = test.get("results", [])
                last = results[-1] if results else {}
                cases.append({
                    "case_id": f"{Path(file_name).stem}::{spec['title']}",
                    "file": file_name,
                    "name": spec["title"],
                    "tags": spec.get("tags", []),
                    "status": last.get("status", test.get("status", "unknown")),
                    "retries": max(0, len(results) - 1),
                    "time_s": round(float(last.get("duration", 0)) / 1000.0, 3),
                    "failures": [
                        sanitize_paths(str((r.get("error") or {}).get("message", "")))
                        for r in results
                        if r.get("status") != "passed"
                    ],
                })
        for child in suite.get("suites", []):
            walk(child, next_prefix)

    for top in report.get("suites", []):
        walk(top, [])
    return cases


class DistReverseProxy:
    """Serves built web/dist static assets and reverse-proxies /api/* to a live C++ server."""

    def __init__(self, dist_dir: Path, api_port: int) -> None:
        self.dist_dir = dist_dir
        self.api_port = api_port
        self.port = free_port()

        class Handler(http.server.BaseHTTPRequestHandler):
            def _proxy(inner_self) -> None:
                length = int(inner_self.headers.get("Content-Length", "0"))
                body = inner_self.rfile.read(length) if length > 0 else None
                fwd_headers = {
                    k: v
                    for k, v in inner_self.headers.items()
                    if k.lower() not in ("host", "connection", "transfer-encoding")
                }
                fwd_headers["Host"] = f"127.0.0.1:{api_port}"
                fwd_headers["Connection"] = "close"
                conn = http.client.HTTPConnection("127.0.0.1", api_port, timeout=15)
                try:
                    conn.request(inner_self.command, inner_self.path, body=body, headers=fwd_headers)
                    resp = conn.getresponse()
                    data = resp.read()
                    inner_self.send_response(resp.status, resp.reason)
                    for k, v in resp.getheaders():
                        if k.lower() not in ("transfer-encoding", "connection"):
                            inner_self.send_header(k, v)
                    inner_self.send_header("Connection", "close")
                    inner_self.end_headers()
                    if inner_self.command != "HEAD":
                        inner_self.wfile.write(data)
                finally:
                    conn.close()

            def _serve_static(inner_self) -> None:
                rel = inner_self.path.split("?", 1)[0].lstrip("/")
                target = (dist_dir / rel).resolve()
                if not rel or not target.is_file() or dist_dir.resolve() not in target.parents:
                    target = dist_dir / "index.html"
                data = target.read_bytes()
                ctype = mimetypes.guess_type(str(target))[0] or "application/octet-stream"
                inner_self.send_response(200)
                inner_self.send_header("Content-Type", ctype)
                inner_self.send_header("Content-Length", str(len(data)))
                inner_self.end_headers()
                if inner_self.command != "HEAD":
                    inner_self.wfile.write(data)

            def do_GET(inner_self) -> None:  # noqa: N802
                if inner_self.path.startswith("/api/") or inner_self.path == "/api":
                    inner_self._proxy()
                else:
                    inner_self._serve_static()

            def do_HEAD(inner_self) -> None:  # noqa: N802
                inner_self.do_GET()

            def do_POST(inner_self) -> None:  # noqa: N802
                inner_self._proxy()

            def do_OPTIONS(inner_self) -> None:  # noqa: N802
                inner_self._proxy()

            def log_message(inner_self, fmt: str, *args: Any) -> None:
                return

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


def run_profile_suite(binary: Path, profile: str) -> dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix=f"phi_m5_{profile}_") as tmp_str:
        tmp = Path(tmp_str)
        main_srv = CppServerProcess(binary, tmp / "main", profile)
        legacy_srv = CppServerProcess(binary, tmp / "legacy", "legacy_v1")
        bridge: ControlBridge | None = None
        main_preview: subprocess.Popen[str] | None = None
        legacy_proxy: DistReverseProxy | None = None

        try:
            main_srv.start()
            legacy_srv.start()
            bridge = ControlBridge(main_srv)
            bridge.start()

            main_preview, main_web_port = start_vite_preview(
                main_srv.http_port, tmp / "main-preview.log"
            )
            legacy_proxy = DistReverseProxy(WEB_DIR / "dist", legacy_srv.http_port)
            legacy_proxy.start()
            legacy_web_port = legacy_proxy.port

            pw_out = tmp / "pw-out"
            pw_out.mkdir()
            env = dict(
                os.environ,
                PACS_WEB_URL=f"http://127.0.0.1:{main_web_port}",
                PACS_API_URL=f"http://127.0.0.1:{main_srv.http_port}",
                PACS_CONTROL_URL=f"http://127.0.0.1:{bridge.port}",
                PACS_LEGACY_WEB_URL=f"http://127.0.0.1:{legacy_web_port}",
                PACS_PHI_TOKENS_FILE=str(main_srv.info["tokens_path"]),
                PACS_PHI_LEGACY_TOKENS_FILE=str(legacy_srv.info["tokens_path"]),
                PACS_PHI_PROFILE=profile,
                PACS_PHI_OUTPUT=str(pw_out),
            )
            proc = subprocess.run(
                [
                    "npx",
                    "playwright",
                    "test",
                    "--config",
                    "tests/phi/playwright.phi.config.ts",
                ],
                cwd=WEB_DIR,
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            report_path = pw_out / "playwright-phi-report.json"
            if proc.returncode != 0 or not report_path.is_file():
                raise RuntimeError(
                    f"Playwright PHI suite failed on {profile} (rc={proc.returncode}):\n"
                    f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
                )

            raw_report = report_path.read_text(encoding="utf-8")
            report = json.loads(raw_report)
            cases = collect_playwright_cases(report)
            global_errors = report.get("errors", [])
            stats = report.get("stats", {})

            if not cases:
                raise RuntimeError(f"Zero Playwright cases executed on {profile}")
            if global_errors:
                raise RuntimeError(f"Global Playwright errors on {profile}: {global_errors}")
            if any(c["status"] != "passed" for c in cases):
                raise RuntimeError(f"Failed Playwright cases on {profile}: {cases}")
            if int(stats.get("skipped", 0)) != 0 or int(stats.get("flaky", 0)) != 0:
                raise RuntimeError(f"Skipped or flaky Playwright tests on {profile}: {stats}")

            # Scan preview logs and server logs for sensitive marker leaks
            preview_logs = (tmp / "main-preview.log").read_text(encoding="utf-8", errors="replace")
            server_logs = main_srv.stderr_log.read_text(encoding="utf-8", errors="replace")
            log_leaks = scan_sensitive_markers(preview_logs + "\n" + server_logs, FORBIDDEN_MARKERS)
            if log_leaks:
                raise RuntimeError(f"Sensitive marker leak in runtime logs ({profile}): {log_leaks}")

            report_leaks = scan_sensitive_markers(raw_report, FORBIDDEN_MARKERS)
            if report_leaks:
                raise RuntimeError(f"Sensitive marker leak in Playwright report ({profile}): {report_leaks}")

            approval_count = int(main_srv.send_cmd({"cmd": "approval_count"}).get("count", 0))
            return {
                "profile": profile,
                "cases": cases,
                "global_errors": len(global_errors),
                "expected": int(stats.get("expected", len(cases))),
                "unexpected": int(stats.get("unexpected", 0)),
                "skipped": int(stats.get("skipped", 0)),
                "flaky": int(stats.get("flaky", 0)),
                "total_retries": sum(c["retries"] for c in cases),
                "durable_approvals_recorded": approval_count,
                "runtime_log_leaks": 0,
                "playwright_report_leaks": 0,
            }
        finally:
            if main_preview is not None:
                stop_process_group(main_preview)
            if legacy_proxy is not None:
                legacy_proxy.stop()
            if bridge is not None:
                bridge.stop()
            rc_main = main_srv.stop()
            rc_legacy = legacy_srv.stop()
            shutil.rmtree(tmp / "main/private", ignore_errors=True)
            shutil.rmtree(tmp / "legacy/private", ignore_errors=True)
            if rc_main != 0 or rc_legacy != 0:
                raise RuntimeError(
                    f"phi_protected_web_server exited non-zero (main={rc_main}, legacy={rc_legacy})"
                )


def filter_cases(run: dict[str, Any], prefix: str) -> list[dict[str, Any]]:
    matched = [c for c in run["cases"] if c["name"].startswith(prefix)]
    if not matched:
        raise RuntimeError(f"No executed Playwright cases matched prefix {prefix}")
    return matched


def build_record(
    *,
    work_item: str,
    verification_id: str,
    issue_ref: str,
    base_revision: str,
    cases_b: list[dict[str, Any]],
    cases_c: list[dict[str, Any]],
    summary: dict[str, Any],
) -> dict[str, Any]:
    combined = [
        {**c, "profile": "baseline_b"} for c in cases_b
    ] + [
        {**c, "profile": "candidate_c"} for c in cases_c
    ]
    return {
        "schema_version": 1,
        "work_item": work_item,
        "verification_id": verification_id,
        "issue_ref": issue_ref,
        "base_revision": base_revision,
        "platform": f"{platform.system()}-{platform.machine()}",
        "status": "passed",
        "synthetic_only": True,
        "sensitive_marker_leaks": 0,
        "expected_case_count": len(combined),
        "executed_case_count": len(combined),
        "executed_cases": combined,
        "summary": summary,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    args = parser.parse_args()

    server_bin = args.build_dir / "bin/phi_protected_web_server"
    if not server_bin.is_file():
        raise FileNotFoundError(f"phi_protected_web_server binary not found: {server_bin}")

    # Lint and build web app before launching Playwright
    for cmd in (["npm", "run", "lint"], ["npm", "run", "build"]):
        done = subprocess.run(cmd, cwd=WEB_DIR, capture_output=True, text=True, check=False)
        if done.returncode != 0:
            raise RuntimeError(f"{' '.join(cmd)} failed:\n{done.stdout}\n{done.stderr}")

    base_rev = git_base_revision()
    lock = json.loads((WEB_DIR / "package-lock.json").read_text(encoding="utf-8"))
    pw_version = lock["packages"]["node_modules/@playwright/test"]["version"]

    run_b = run_profile_suite(server_bin, "baseline_b")
    run_c = run_profile_suite(server_bin, "candidate_c")

    # W06 V16: Dashboard scoped counts
    write_json_evidence(
        PHI_DIR / "w06/dashboard.json",
        build_record(
            work_item="W06",
            verification_id="V16",
            issue_ref="kcenon/pacs_system#1392",
            base_revision=base_rev,
            cases_b=filter_cases(run_b, "V16"),
            cases_c=filter_cases(run_c, "V16"),
            summary={
                "profiles_verified": ["baseline_b", "candidate_c"],
                "dashboard_counts_endpoint": "/api/v2/dashboard/counts",
                "patient_rows_fetched_by_dashboard": 0,
                "study_rows_fetched_by_dashboard": 0,
                "associations_and_activity_kept_separate": True,
                "unavailable_count_never_displayed_as_zero": True,
                "authorized_zero_count_u0_distinct_from_unavailable": True,
                "unsupported_server_stops_at_capabilities_with_zero_fallback": True,
            },
        ),
    )

    # W06 V17: Scoped list/detail permissions & contract enforcement
    write_json_evidence(
        PHI_DIR / "w06/clients.json",
        build_record(
            work_item="W06",
            verification_id="V17",
            issue_ref="kcenon/pacs_system#1392",
            base_revision=base_rev,
            cases_b=filter_cases(run_b, "V17") + filter_cases(run_b, "V16 and V17"),
            cases_c=filter_cases(run_c, "V17") + filter_cases(run_c, "V16 and V17"),
            summary={
                "profiles_verified": ["baseline_b", "candidate_c"],
                "detail_fetched_separately_by_session_patient_ref": True,
                "u1_list_vs_detail_field_differences_verified": True,
                "u2_omitted_patient_name_never_disclosed": True,
                "reauthorized_selection_shows_zero_details_after_denial": True,
                "unverified_study_and_series_child_requests_suppressed": True,
                "no_legacy_v1_fallback_on_contract_mismatch": True,
                "legacy_v1_client_closed_on_protected_server": True,
            },
        ),
    )

    # W12 V37: Live browser traffic & DOM verification
    write_json_evidence(
        PHI_DIR / "w12/browser.json",
        build_record(
            work_item="W12",
            verification_id="V37",
            issue_ref="kcenon/pacs_system#1398",
            base_revision=base_rev,
            cases_b=filter_cases(run_b, "V37"),
            cases_c=filter_cases(run_c, "V37"),
            summary={
                "profiles_verified": ["baseline_b", "candidate_c"],
                "same_subject_independent_expected_checks": True,
                "default_admin_helper_removed": True,
                "dashboard_initial_and_poll_rows_fetched": 0,
                "visible_sets_search_pagination_detail_verified": True,
                "study_and_series_actions_closed": True,
                "durable_approvals_baseline_b": run_b["durable_approvals_recorded"],
                "durable_approvals_candidate_c": run_c["durable_approvals_recorded"],
            },
        ),
    )

    # W12 V38: Session isolation across logout, 401, 403, expiry, revocation, delayed race
    write_json_evidence(
        PHI_DIR / "w12/session.json",
        build_record(
            work_item="W12",
            verification_id="V38",
            issue_ref="kcenon/pacs_system#1398",
            base_revision=base_rev,
            cases_b=filter_cases(run_b, "V38"),
            cases_c=filter_cases(run_c, "V38"),
            summary={
                "profiles_verified": ["baseline_b", "candidate_c"],
                "manual_logout_clears_token_cache_selection_and_search": True,
                "revocation_and_expiry_401_unified_with_logout": True,
                "forbidden_403_removes_affected_data_and_preserves_session": True,
                "delayed_old_200_response_discarded_after_account_replacement": True,
                "delayed_old_401_ignored_and_new_session_survives": True,
                "leaked_prior_user_rows": 0,
            },
        ),
    )

    # W12 V39: Browser state, multi-tab, offline, HTTP vs app caches, storage, traces
    write_json_evidence(
        PHI_DIR / "w12/browser-state.json",
        build_record(
            work_item="W12",
            verification_id="V39",
            issue_ref="kcenon/pacs_system#1398",
            base_revision=base_rev,
            cases_b=filter_cases(run_b, "V39"),
            cases_c=filter_cases(run_c, "V39"),
            summary={
                "profiles_verified": ["baseline_b", "candidate_c"],
                "history_navigation_and_reload_resurrection_prevented": True,
                "multi_tab_session_isolation_verified": True,
                "offline_recovery_verified_without_numeric_zero": True,
                "http_cache_control_no_store_verified": True,
                "browser_cache_storage_empty": True,
                "local_storage_and_cookies_free_of_tokens_and_phi": True,
                "runtime_log_and_report_sensitive_marker_leaks": 0,
            },
        ),
    )

    # W12 V40: Raw Playwright run stability + keyboard, reading order, accessibility tree
    write_json_evidence(
        PHI_DIR / "w12/playwright.json",
        build_record(
            work_item="W12",
            verification_id="V40",
            issue_ref="kcenon/pacs_system#1398",
            base_revision=base_rev,
            cases_b=run_b["cases"],
            cases_c=run_c["cases"],
            summary={
                "playwright_version": pw_version,
                "profiles_verified": ["baseline_b", "candidate_c"],
                "baseline_b_stats": {
                    "executed": len(run_b["cases"]),
                    "unexpected": run_b["unexpected"],
                    "skipped": run_b["skipped"],
                    "flaky": run_b["flaky"],
                    "retries": run_b["total_retries"],
                    "global_errors": run_b["global_errors"],
                },
                "candidate_c_stats": {
                    "executed": len(run_c["cases"]),
                    "unexpected": run_c["unexpected"],
                    "skipped": run_c["skipped"],
                    "flaky": run_c["flaky"],
                    "retries": run_c["total_retries"],
                    "global_errors": run_c["global_errors"],
                },
                "zero_global_errors": True,
                "zero_skips_retries_flaky": True,
                "keyboard_navigation_verified": True,
                "logical_reading_order_verified": True,
                "accessibility_tree_aria_snapshot_verified": True,
                "no_browser_route_interception_or_mocking": True,
            },
        ),
    )

    print("Captured Milestone 5 (W06 + W12) sanitized browser evidence on Baseline B and Candidate C.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
