#!/usr/bin/env python3
"""Verify native host CLI tools against a DCMTK Docker peer or loopback PACS server (#1327)."""

from __future__ import annotations

import argparse
from contextlib import ExitStack, contextmanager
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_LOCK = ROOT / "validation" / "dcmtk" / "lock.json"
DEFAULT_FIXTURE = ROOT / "tools" / "integration_tests" / "test_data" / "ct_minimal.dcm"
DEFAULT_STUDY_UID = "1.2.826.0.1.3680043.9.9999.1764657868553.1"
DEFAULT_SOP_UID = "1.2.826.0.1.3680043.9.9999.1764657868553.3"
DIAGNOSTIC_TOOLS = ("valgrind", "gdb", "lldb", "strace", "lsof", "dtrace", "nc", "docker", "openssl")


def resolve_binary(bin_dir: Path, name: str, system: str | None = None) -> Path:
    """Resolve an executable in bin_dir, handling Windows .exe and multi-config directories."""
    sys_name = system or platform.system()
    candidates = (
        [bin_dir / f"{name}.exe", bin_dir / "Release" / f"{name}.exe", bin_dir / name]
        if sys_name == "Windows"
        else [bin_dir / name, bin_dir / f"{name}.exe"]
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(f"CLI binary not found in {bin_dir}: {name}")


def collect_platform_properties(mode: str, lock: dict[str, object]) -> dict[str, object]:
    """Record OS, architecture, peer binding, and diagnostic tool availability as platform properties."""
    tools: dict[str, dict[str, object]] = {}
    for tool in DIAGNOSTIC_TOOLS:
        resolved = shutil.which(tool)
        tools[tool] = {
            "available": resolved is not None,
            "path": resolved,
            "classification": "available" if resolved else "platform_property_unavailable",
        }
    return {
        "os": platform.system(),
        "os_release": platform.release(),
        "machine": platform.machine(),
        "python_version": platform.python_version(),
        "peer_mode": mode,
        "peer_repository": lock.get("repository", ""),
        "peer_revision": lock.get("revision", ""),
        "diagnostic_tools": tools,
    }


def dcmtk_compose_config(peer_image: str, pacs_port: int, mwl_port: int) -> dict[str, object]:
    """Build a loopback-bound Docker Compose configuration for primary PACS and MWL DCMTK peers."""
    common_env = {
        "DICOM_PORT": "11112",
        "DICOM_TRANSFER_SYNTAX": "uncompressed",
        "DICOM_MOVE_TRANSFER_SYNTAX": "uncompressed",
        "PACS1_AE_TITLE": "DCMTK_PACS",
        "PACS2_AE_TITLE": "DCMTK_PAC2",
        "STORESCP_AE_TITLE": "STORE_SCP",
        "TEST_SCU_AE_TITLE": "TEST_SCU",
        "MAX_PDU_SIZE": "16384",
        "MAX_ASSOCIATIONS": "16",
        "MAX_STUDIES": "200",
        "MAX_BYTES_PER_STUDY": "1024mb",
        "GENERATE_TEST_DATA": "false",
    }
    return {
        "services": {
            "pacs-server": {
                "image": peer_image,
                "environment": common_env | {
                    "ROLE": "pacs-server",
                    "AE_TITLE": "DCMTK_PACS",
                    "CONFIG_TEMPLATE": "/etc/dcmtk/dcmqrscp-primary.cfg.template",
                    "STORAGE_DIR": "/dicom/db",
                },
                "ports": [f"127.0.0.1:{pacs_port}:11112"],
                "volumes": ["primary:/dicom/db"],
                "healthcheck": {
                    "test": ["CMD", "echoscu", "-aec", "DCMTK_PACS", "localhost", "11112"],
                    "interval": "2s",
                    "timeout": "3s",
                    "retries": 60,
                },
                "cap_drop": ["ALL"],
            },
            "mwl-server": {
                "image": peer_image,
                "environment": common_env | {
                    "ROLE": "worklist",
                    "AE_TITLE": "DCMTK_WLM",
                    "WLM_AE_TITLE": "DCMTK_WLM",
                    "WLM_STATION_AE": "MODALITY01",
                },
                "ports": [f"127.0.0.1:{mwl_port}:11112"],
                "healthcheck": {
                    "test": ["CMD", "echoscu", "-aec", "DCMTK_WLM", "localhost", "11112"],
                    "interval": "2s",
                    "timeout": "3s",
                    "retries": 60,
                },
            },
        },
        "volumes": {"primary": {}},
    }


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _wait_port(host: str, port: int, timeout_sec: float = 15.0) -> None:
    deadline = time.monotonic() + timeout_sec
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.25):
                return
        except OSError:
            time.sleep(0.1)
    raise TimeoutError(f"Timed out waiting for {host}:{port}")


def _run_case(case_id: str, cmd: list[str], allowed_codes: tuple[int, ...] = (0,), timeout: int = 60) -> tuple[dict[str, object], subprocess.CompletedProcess[str]]:
    started = time.monotonic()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
    elapsed_ms = int((time.monotonic() - started) * 1000)
    ok = proc.returncode in allowed_codes
    record = {
        "id": case_id,
        "command": cmd,
        "exit_code": proc.returncode,
        "expected_exit_codes": list(allowed_codes),
        "elapsed_ms": elapsed_ms,
        "passed": ok,
        "detail": "" if ok else proc.stdout[-2000:],
    }
    return record, proc


def run_cli_suite(
    bin_dir: Path,
    mode: str,
    peer_host: str,
    pacs_port: int,
    mwl_port: int,
    pacs_ae: str,
    wlm_ae: str,
    fixture: Path,
    study_uid: str,
    sop_uid: str,
    work_dir: Path,
) -> list[dict[str, object]]:
    """Run echo, store, query, C-GET retrieve, and worklist CLI checks against the target peer."""
    echo_scu = str(resolve_binary(bin_dir, "echo_scu"))
    store_scu = str(resolve_binary(bin_dir, "store_scu"))
    query_scu = str(resolve_binary(bin_dir, "query_scu"))
    retrieve_scu = str(resolve_binary(bin_dir, "retrieve_scu"))
    worklist_scu = str(resolve_binary(bin_dir, "worklist_scu"))

    records: list[dict[str, object]] = []

    rec, _ = _run_case(
        "native.echo",
        [echo_scu, "-aet", "TEST_SCU", "-aec", pacs_ae, peer_host, str(pacs_port)],
    )
    records.append(rec)
    if not rec["passed"]:
        return records

    rec, _ = _run_case(
        "native.store",
        [store_scu, "-aet", "TEST_SCU", "-aec", pacs_ae, peer_host, str(pacs_port), str(fixture)],
    )
    records.append(rec)
    if not rec["passed"]:
        return records

    rec, proc = _run_case(
        "native.query",
        [
            query_scu,
            peer_host,
            str(pacs_port),
            pacs_ae,
            "--calling-ae",
            "TEST_SCU",
            "--level",
            "STUDY",
            "--study-uid",
            study_uid,
            "--format",
            "json",
        ],
    )
    if rec["passed"]:
        try:
            qdoc = json.loads(proc.stdout)
            results = qdoc.get("results") or []
            matched = any(
                study_uid
                in str(row.get("studyInstanceUid") or row.get("studyInstanceUID") or row.get("StudyInstanceUID") or "")
                for row in results
            )
            if int(qdoc.get("resultCount", 0)) < 1 or not matched:
                rec["passed"] = False
                rec["detail"] = f"query_scu did not return {study_uid}: {proc.stdout[:1000]}"
            else:
                rec["detail"] = f"resultCount={qdoc['resultCount']}"
        except json.JSONDecodeError as exc:
            rec["passed"] = False
            rec["detail"] = f"invalid query_scu JSON: {exc}; output={proc.stdout[:1000]}"
    records.append(rec)

    get_dir = work_dir / "cget-out"
    get_dir.mkdir(parents=True, exist_ok=True)
    rec, proc = _run_case(
        "native.retrieve_get",
        [
            retrieve_scu,
            peer_host,
            str(pacs_port),
            pacs_ae,
            "--calling-ae",
            "TEST_SCU",
            "--mode",
            "get",
            "--study-uid",
            study_uid,
            "--output",
            str(get_dir),
            "--no-progress",
        ],
    )
    if rec["passed"]:
        files = [p for p in get_dir.rglob("*") if p.is_file() and p.stat().st_size > 0]
        sop_bytes = sop_uid.encode("ascii")
        has_sop = any(sop_bytes in p.read_bytes() for p in files)
        if not files or not has_sop:
            rec["passed"] = False
            rec["detail"] = f"retrieved {len(files)} file(s), sop_uid present={has_sop}"
        else:
            rec["detail"] = f"retrieved {len(files)} file(s) containing {sop_uid}"
    records.append(rec)

    mwl_allowed = (0, 1) if mode == "native-loopback" else (0,)
    rec, proc = _run_case(
        "native.worklist",
        [worklist_scu, "-aet", "TEST_SCU", "-aec", wlm_ae, "-o", "json", peer_host, str(mwl_port)],
        allowed_codes=mwl_allowed,
    )
    if rec["passed"]:
        try:
            wdoc = json.loads(proc.stdout)
            items = wdoc.get("worklistItems") or []
            if mode == "native-loopback":
                if "worklistItems" not in wdoc or int(wdoc.get("resultCount", -1)) != 0:
                    rec["passed"] = False
                    rec["detail"] = f"unexpected loopback worklist JSON: {proc.stdout[:1000]}"
                else:
                    rec["detail"] = "worklist_scu queried native worklist SCP (0 items)"
            else:
                patient_ids = {str((item.get("patient") or {}).get("id", "")) for item in items}
                if int(wdoc.get("resultCount", 0)) != 3 or patient_ids != {"PAT001", "PAT002", "PAT003"}:
                    rec["passed"] = False
                    rec["detail"] = f"MWL mismatch: resultCount={wdoc.get('resultCount')} ids={sorted(patient_ids)}"
                else:
                    rec["detail"] = "3 pinned DCMTK MWL items verified (PAT001..PAT003)"
        except json.JSONDecodeError as exc:
            rec["passed"] = False
            rec["detail"] = f"invalid worklist_scu JSON: {exc}; output={proc.stdout[:1000]}"
    records.append(rec)

    return records


def _ensure_peer_image(lock: dict[str, object], temp_dir: Path) -> str:
    revision = str(lock["revision"])
    repo = str(lock["repository"])
    image = f"pacs-native-cli-peer:{revision[:12]}"
    inspect = subprocess.run(["docker", "image", "inspect", image], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    if inspect.returncode == 0:
        data = json.loads(inspect.stdout)
        if data and ((data[0].get("Config") or {}).get("Labels") or {}).get("pacs.validation.peer-revision") == revision:
            return image

    peer_src = temp_dir / "dcmtk-docker"
    subprocess.run(["git", "init", str(peer_src)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["git", "-C", str(peer_src), "fetch", "--depth", "1", repo, revision], check=True)
    subprocess.run(["git", "-C", str(peer_src), "checkout", "--detach", "FETCH_HEAD"], check=True)
    subprocess.run(
        ["docker", "build", "--label", f"pacs.validation.peer-revision={revision}", "-t", image, str(peer_src)],
        check=True,
    )
    return image


@contextmanager
def _managed_dcmtk_docker(lock: dict[str, object], temp_dir: Path):
    image = _ensure_peer_image(lock, temp_dir)
    pacs_port = _free_port()
    mwl_port = _free_port()
    while mwl_port == pacs_port:
        mwl_port = _free_port()
    compose_path = temp_dir / "compose.json"
    compose_path.write_text(json.dumps(dcmtk_compose_config(image, pacs_port, mwl_port), indent=2) + "\n", encoding="utf-8")
    project = f"pacs-native-cli-{uuid.uuid4().hex[:10]}"
    dc = ["docker", "compose", "-p", project, "-f", str(compose_path)]
    try:
        subprocess.run([*dc, "up", "-d", "--no-build", "--wait", "--wait-timeout", "150"], check=True)
        yield pacs_port, mwl_port
    finally:
        subprocess.run([*dc, "down", "--volumes", "--remove-orphans", "--timeout", "5"], check=False)


@contextmanager
def _managed_native_pacs(bin_dir: Path, temp_dir: Path, ae_title: str):
    pacs_server = resolve_binary(bin_dir, "pacs_server")
    port = _free_port()
    storage_dir = temp_dir / "archive"
    db_path = temp_dir / "index.db"
    proc = subprocess.Popen(
        [
            str(pacs_server),
            "--port",
            str(port),
            "--ae-title",
            ae_title,
            "--storage-dir",
            str(storage_dir),
            "--db-path",
            str(db_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        _wait_port("127.0.0.1", port, timeout_sec=20.0)
        yield port, port
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def _git_revision() -> str:
    proc = subprocess.run(
        ["git", "-C", str(ROOT), "rev-parse", "HEAD"],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    return proc.stdout.strip() if proc.returncode == 0 else "unknown"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--mode", choices=("dcmtk-docker", "external-dcmtk", "native-loopback"), default="dcmtk-docker")
    parser.add_argument("--peer-host", default="127.0.0.1")
    parser.add_argument("--pacs-port", type=int, default=0)
    parser.add_argument("--mwl-port", type=int, default=0)
    parser.add_argument("--pacs-ae", default="")
    parser.add_argument("--wlm-ae", default="")
    parser.add_argument("--fixture", type=Path, default=DEFAULT_FIXTURE)
    parser.add_argument("--study-uid", default=DEFAULT_STUDY_UID)
    parser.add_argument("--sop-uid", default=DEFAULT_SOP_UID)
    parser.add_argument("--evidence-out", type=Path)
    args = parser.parse_args(argv)

    bin_dir = (args.build_dir / "bin").resolve()
    if not bin_dir.is_dir():
        bin_dir = args.build_dir.resolve()

    lock = json.loads(DEFAULT_LOCK.read_text(encoding="utf-8"))
    props = collect_platform_properties(args.mode, lock)
    default_ae = "PACS_NATIVE" if args.mode == "native-loopback" else "DCMTK_PACS"
    default_wlm = "PACS_NATIVE" if args.mode == "native-loopback" else "DCMTK_WLM"
    pacs_ae = args.pacs_ae or default_ae
    wlm_ae = args.wlm_ae or default_wlm

    cases: list[dict[str, object]] = []
    error_message = ""
    with tempfile.TemporaryDirectory(prefix="pacs-native-cli-") as tmp_str, ExitStack() as stack:
        temp_dir = Path(tmp_str)
        try:
            if args.mode == "dcmtk-docker":
                pacs_port, mwl_port = stack.enter_context(_managed_dcmtk_docker(lock, temp_dir))
                peer_host = "127.0.0.1"
            elif args.mode == "native-loopback":
                pacs_port, mwl_port = stack.enter_context(_managed_native_pacs(bin_dir, temp_dir, pacs_ae))
                peer_host = "127.0.0.1"
            else:
                if args.pacs_port <= 0 or args.mwl_port <= 0:
                    raise ValueError("--external-dcmtk requires --pacs-port and --mwl-port")
                pacs_port, mwl_port, peer_host = args.pacs_port, args.mwl_port, args.peer_host

            cases = run_cli_suite(
                bin_dir=bin_dir,
                mode=args.mode,
                peer_host=peer_host,
                pacs_port=pacs_port,
                mwl_port=mwl_port,
                pacs_ae=pacs_ae,
                wlm_ae=wlm_ae,
                fixture=args.fixture.resolve(),
                study_uid=args.study_uid,
                sop_uid=args.sop_uid,
                work_dir=temp_dir,
            )
        except Exception as exc:
            error_message = str(exc)

    passed = not error_message and len(cases) == 5 and all(bool(c["passed"]) for c in cases)
    evidence = {
        "schema_version": 1,
        "kind": "native-cli-peer",
        "source_revision": _git_revision(),
        "platform_properties": props,
        "cases": cases,
        "error": error_message,
        "status": "passed" if passed else "failed",
    }

    if args.evidence_out:
        args.evidence_out.parent.mkdir(parents=True, exist_ok=True)
        args.evidence_out.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(evidence, indent=2), flush=True)
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
