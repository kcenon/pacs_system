#!/usr/bin/env python3
"""Independent stdlib-only verifier for real AWS/Azure SDK builds against
containerized VersityGW (S3) and Azurite (Azure Blob) emulators (#1324 Phase 1).
"""

from __future__ import annotations

import argparse
import base64
import datetime as dt
import email.utils
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import xml.etree.ElementTree as ET


DEFAULT_S3_ENDPOINT = "http://127.0.0.1:17070"
DEFAULT_S3_BUCKET = "pacs-cloud-sdk-bucket"
DEFAULT_S3_REGION = "us-east-1"
DEFAULT_S3_ACCESS_KEY = "pacsaccesskey"
DEFAULT_S3_SECRET_KEY = "pacssecretkey"

DEFAULT_AZURE_ENDPOINT = "http://127.0.0.1:10000/devstoreaccount1"
DEFAULT_AZURE_CONTAINER = "pacs-cloud-sdk-container"
DEFAULT_AZURE_ACCOUNT = "devstoreaccount1"
DEFAULT_AZURE_KEY = (
    "Eby8vdM02xNOcqFlqUwJPLlmEtlCDXJ1OUzFT50uSRZ6IFsuFq2UVErCz4I6t"
    "q/K1SZFPTOtr/KBHBeksoGMGw=="
)


def _pad_dicom_value(raw: bytes, vr: str) -> bytes:
    if len(raw) % 2 == 0:
        return raw
    return raw + (b"\x00" if vr in ("UI", "OB") else b" ")


def _encode_explicit_le(group: int, element: int, vr: str, value: bytes) -> bytes:
    padded = _pad_dicom_value(value, vr)
    vr_bytes = vr.encode("ascii")
    if vr in ("OB", "OW", "OF", "SQ", "UT", "UN"):
        return struct.pack("<HH2sHI", group, element, vr_bytes, 0, len(padded)) + padded
    return struct.pack("<HH2sH", group, element, vr_bytes, len(padded)) + padded


def build_minimal_dicom_bytes(
    study_uid: str,
    series_uid: str,
    sop_uid: str,
    patient_id: str,
    patient_name: str,
) -> bytes:
    """Build a valid Explicit VR Little Endian DICOM Part 10 binary without PACS code."""
    sop_class = b"1.2.840.10008.5.1.4.1.1.2"
    ts_uid = b"1.2.840.10008.1.2.1"
    impl_uid = b"1.2.826.0.1.3680043.10.543.1324.99"

    meta_body = b"".join(
        [
            _encode_explicit_le(0x0002, 0x0001, "OB", b"\x00\x01"),
            _encode_explicit_le(0x0002, 0x0002, "UI", sop_class),
            _encode_explicit_le(0x0002, 0x0003, "UI", sop_uid.encode("ascii")),
            _encode_explicit_le(0x0002, 0x0010, "UI", ts_uid),
            _encode_explicit_le(0x0002, 0x0012, "UI", impl_uid),
        ]
    )
    meta_group_len = _encode_explicit_le(
        0x0002, 0x0000, "UL", struct.pack("<I", len(meta_body))
    )

    dataset = b"".join(
        [
            _encode_explicit_le(0x0008, 0x0016, "UI", sop_class),
            _encode_explicit_le(0x0008, 0x0018, "UI", sop_uid.encode("ascii")),
            _encode_explicit_le(0x0008, 0x0060, "CS", b"CT"),
            _encode_explicit_le(0x0010, 0x0010, "PN", patient_name.encode("ascii")),
            _encode_explicit_le(0x0010, 0x0020, "LO", patient_id.encode("ascii")),
            _encode_explicit_le(0x0020, 0x000D, "UI", study_uid.encode("ascii")),
            _encode_explicit_le(0x0020, 0x000E, "UI", series_uid.encode("ascii")),
        ]
    )

    return (b"\x00" * 128) + b"DICM" + meta_group_len + meta_body + dataset


def _http_exchange(
    scheme: str,
    netloc: str,
    method: str,
    path_and_query: str,
    headers: dict[str, str],
    body: bytes = b"",
    timeout: int = 30,
) -> tuple[int, dict[str, str], bytes]:
    conn_cls = (
        http.client.HTTPSConnection
        if scheme == "https"
        else http.client.HTTPConnection
    )
    conn = conn_cls(netloc, timeout=timeout)
    try:
        conn.request(method, path_and_query, body=body, headers=headers)
        resp = conn.getresponse()
        data = resp.read()
        resp_headers = {k.lower(): v for k, v in resp.getheaders()}
        return resp.status, resp_headers, data
    finally:
        conn.close()


class S3SigV4Client:
    """Minimal pure-stdlib AWS SigV4 path-style S3 HTTP client."""

    def __init__(
        self,
        endpoint: str,
        region: str,
        access_key: str,
        secret_key: str,
        timeout: int = 30,
    ) -> None:
        parsed = urllib.parse.urlsplit(endpoint.rstrip("/"))
        self.scheme = parsed.scheme or "http"
        self.netloc = parsed.netloc
        self.base_path = parsed.path.rstrip("/")
        self.region = region
        self.access_key = access_key
        self.secret_key = secret_key
        self.timeout = timeout

    def _signing_key(self, date_stamp: str) -> bytes:
        k_date = hmac.new(
            ("AWS4" + self.secret_key).encode("utf-8"),
            date_stamp.encode("utf-8"),
            hashlib.sha256,
        ).digest()
        k_region = hmac.new(k_date, self.region.encode("utf-8"), hashlib.sha256).digest()
        k_service = hmac.new(k_region, b"s3", hashlib.sha256).digest()
        return hmac.new(k_service, b"aws4_request", hashlib.sha256).digest()

    @staticmethod
    def _canonical_query(query: str) -> str:
        if not query:
            return ""
        pairs = urllib.parse.parse_qsl(query, keep_blank_values=True)
        encoded = sorted(
            (urllib.parse.quote(k, safe="~"), urllib.parse.quote(v, safe="~"))
            for k, v in pairs
        )
        return "&".join(f"{k}={v}" for k, v in encoded)

    def sign_headers(
        self,
        method: str,
        path: str,
        query: str = "",
        headers: dict[str, str] | None = None,
        payload: bytes = b"",
        amz_date: str | None = None,
    ) -> dict[str, str]:
        if amz_date is None:
            amz_date = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        date_stamp = amz_date[:8]
        payload_hash = hashlib.sha256(payload).hexdigest()

        signed_map: dict[str, str] = {
            "host": self.netloc,
            "x-amz-content-sha256": payload_hash,
            "x-amz-date": amz_date,
        }
        if headers:
            for k, v in headers.items():
                signed_map[k.lower().strip()] = " ".join(v.strip().split())

        sorted_keys = sorted(signed_map.keys())
        canonical_headers = "".join(f"{k}:{signed_map[k]}\n" for k in sorted_keys)
        signed_headers = ";".join(sorted_keys)
        canonical_uri = urllib.parse.quote(path, safe="/~")
        canonical_request = "\n".join(
            [
                method.upper(),
                canonical_uri,
                self._canonical_query(query),
                canonical_headers,
                signed_headers,
                payload_hash,
            ]
        )
        scope = f"{date_stamp}/{self.region}/s3/aws4_request"
        string_to_sign = "\n".join(
            [
                "AWS4-HMAC-SHA256",
                amz_date,
                scope,
                hashlib.sha256(canonical_request.encode("utf-8")).hexdigest(),
            ]
        )
        signature = hmac.new(
            self._signing_key(date_stamp),
            string_to_sign.encode("utf-8"),
            hashlib.sha256,
        ).hexdigest()

        out = dict(headers or {})
        out["Host"] = self.netloc
        out["x-amz-date"] = amz_date
        out["x-amz-content-sha256"] = payload_hash
        out["Authorization"] = (
            f"AWS4-HMAC-SHA256 Credential={self.access_key}/{scope}, "
            f"SignedHeaders={signed_headers}, Signature={signature}"
        )
        return out

    def request(
        self,
        method: str,
        bucket: str,
        key: str = "",
        query: str = "",
        headers: dict[str, str] | None = None,
        payload: bytes = b"",
    ) -> tuple[int, dict[str, str], bytes]:
        clean_key = key.lstrip("/")
        path = f"{self.base_path}/{bucket}" + (f"/{clean_key}" if clean_key else "")
        req_headers = self.sign_headers(method, path, query, headers, payload)
        if payload:
            req_headers["Content-Length"] = str(len(payload))
        target = urllib.parse.quote(path, safe="/~") + (f"?{query}" if query else "")
        return _http_exchange(
            self.scheme, self.netloc, method, target, req_headers, payload, self.timeout
        )

    def health(self) -> int:
        status, _, _ = _http_exchange(
            self.scheme,
            self.netloc,
            "GET",
            f"{self.base_path}/health",
            {"Host": self.netloc},
            b"",
            self.timeout,
        )
        return status

    def create_bucket(self, bucket: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("PUT", bucket)

    def put_object(
        self,
        bucket: str,
        key: str,
        data: bytes,
        content_type: str = "application/octet-stream",
    ) -> tuple[int, dict[str, str], bytes]:
        return self.request(
            "PUT", bucket, key, headers={"Content-Type": content_type}, payload=data
        )

    def get_object(self, bucket: str, key: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("GET", bucket, key)

    def head_object(self, bucket: str, key: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("HEAD", bucket, key)

    def delete_object(self, bucket: str, key: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("DELETE", bucket, key)


class AzureSharedKeyClient:
    """Minimal pure-stdlib Azure Blob SharedKey HTTP client."""

    def __init__(
        self,
        endpoint: str,
        account_name: str,
        account_key_b64: str,
        api_version: str = "2021-08-06",
        timeout: int = 30,
    ) -> None:
        parsed = urllib.parse.urlsplit(endpoint.rstrip("/"))
        self.scheme = parsed.scheme or "http"
        self.netloc = parsed.netloc
        self.base_path = parsed.path.rstrip("/")
        self.account_name = account_name
        self.account_key = base64.b64decode(account_key_b64)
        self.api_version = api_version
        self.timeout = timeout

    def sign_headers(
        self,
        method: str,
        request_path: str,
        query: dict[str, str] | None = None,
        headers: dict[str, str] | None = None,
        payload_len: int = 0,
        ms_date: str | None = None,
    ) -> dict[str, str]:
        if ms_date is None:
            ms_date = email.utils.formatdate(usegmt=True)

        lowered: dict[str, str] = {}
        if headers:
            for k, v in headers.items():
                lowered[k.lower().strip()] = " ".join(v.strip().split())
        lowered["x-ms-date"] = ms_date
        lowered["x-ms-version"] = self.api_version

        content_length_str = str(payload_len) if payload_len > 0 else ""

        canonical_ms = "".join(
            f"{k}:{lowered[k]}\n"
            for k in sorted(lowered)
            if k.startswith("x-ms-")
        )

        # Azurite path-style uses authenticationPath verbatim after /{account_name}.
        canonical_resource = f"/{self.account_name}{request_path}"
        if query:
            for qk in sorted(query, key=str.lower):
                canonical_resource += f"\n{qk.lower()}:{query[qk]}"

        string_to_sign = "\n".join(
            [
                method.upper(),
                lowered.get("content-encoding", ""),
                lowered.get("content-language", ""),
                content_length_str,
                lowered.get("content-md5", ""),
                lowered.get("content-type", ""),
                "" if "x-ms-date" in lowered else lowered.get("date", ""),
                lowered.get("if-modified-since", ""),
                lowered.get("if-match", ""),
                lowered.get("if-none-match", ""),
                lowered.get("if-unmodified-since", ""),
                lowered.get("range", ""),
                canonical_ms + canonical_resource,
            ]
        )

        sig = base64.b64encode(
            hmac.new(
                self.account_key,
                string_to_sign.encode("utf-8"),
                hashlib.sha256,
            ).digest()
        ).decode("ascii")

        out = dict(headers or {})
        out["x-ms-date"] = ms_date
        out["x-ms-version"] = self.api_version
        out["Authorization"] = f"SharedKey {self.account_name}:{sig}"
        return out

    def request(
        self,
        method: str,
        container: str,
        blob_name: str = "",
        query: dict[str, str] | None = None,
        headers: dict[str, str] | None = None,
        payload: bytes = b"",
    ) -> tuple[int, dict[str, str], bytes]:
        clean_blob = blob_name.lstrip("/")
        raw_path = f"{self.base_path}/{container}" + (
            f"/{clean_blob}" if clean_blob else ""
        )
        encoded_path = urllib.parse.quote(raw_path, safe="/~")
        req_headers = self.sign_headers(
            method, encoded_path, query, headers, len(payload)
        )
        if method.upper() in ("PUT", "POST") or payload:
            req_headers["Content-Length"] = str(len(payload))
        qs = (
            "?" + urllib.parse.urlencode(sorted(query.items()))
            if query
            else ""
        )
        return _http_exchange(
            self.scheme,
            self.netloc,
            method,
            encoded_path + qs,
            req_headers,
            payload,
            self.timeout,
        )

    def create_container(self, container: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("PUT", container, query={"restype": "container"})

    def put_blob(
        self,
        container: str,
        blob_name: str,
        data: bytes,
        content_type: str = "application/octet-stream",
    ) -> tuple[int, dict[str, str], bytes]:
        return self.request(
            "PUT",
            container,
            blob_name,
            headers={"x-ms-blob-type": "BlockBlob", "Content-Type": content_type},
            payload=data,
        )

    def get_blob(self, container: str, blob_name: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("GET", container, blob_name)

    def head_blob(self, container: str, blob_name: str) -> tuple[int, dict[str, str], bytes]:
        return self.request("HEAD", container, blob_name)

    def delete_blob(
        self, container: str, blob_name: str
    ) -> tuple[int, dict[str, str], bytes]:
        return self.request("DELETE", container, blob_name)


def wait_for_peers(
    s3_client: S3SigV4Client, azure_endpoint: str, timeout_seconds: int
) -> None:
    parsed_az = urllib.parse.urlsplit(azure_endpoint)
    az_host = parsed_az.hostname or "127.0.0.1"
    az_port = parsed_az.port or (443 if parsed_az.scheme == "https" else 80)

    deadline = time.monotonic() + timeout_seconds
    last_err = ""
    while time.monotonic() < deadline:
        try:
            s3_ok = s3_client.health() == 200
        except OSError as exc:
            s3_ok = False
            last_err = f"s3 health: {exc}"

        az_ok = False
        try:
            with socket.create_connection((az_host, az_port), timeout=2):
                az_ok = True
        except OSError as exc:
            last_err = f"azurite connect: {exc}"

        if s3_ok and az_ok:
            return
        time.sleep(0.5)

    raise RuntimeError(
        f"Cloud storage emulators not ready within {timeout_seconds}s ({last_err})"
    )


def verify_sdk_linkage(binary: Path) -> dict[str, object]:
    """Verify binary links real AWS S3 and Azure Blob SDK code, not mocks."""
    if not binary.is_file():
        raise FileNotFoundError(f"Test binary not found: {binary}")

    chunks: list[str] = []
    if shutil.which("ldd"):
        res = subprocess.run(
            ["ldd", str(binary)], capture_output=True, text=True, check=False
        )
        chunks.append(res.stdout + "\n" + res.stderr)
    elif shutil.which("otool"):
        res = subprocess.run(
            ["otool", "-L", str(binary)], capture_output=True, text=True, check=False
        )
        chunks.append(res.stdout + "\n" + res.stderr)

    if shutil.which("nm"):
        res = subprocess.run(
            ["nm", "-C", str(binary)], capture_output=True, text=True, check=False
        )
        chunks.append(res.stdout)

    if shutil.which("strings"):
        res = subprocess.run(
            ["strings", str(binary)], capture_output=True, text=True, check=False
        )
        chunks.append(res.stdout)

    corpus = "\n".join(chunks)
    aws_markers = (
        "aws-cpp-sdk-s3",
        "Aws::S3::S3Client",
        "aws-sdk-cpp/",
    )
    azure_markers = (
        "azure-storage-blobs",
        "Azure::Storage::Blobs::BlobContainerClient",
        "azsdk-cpp-storage-blobs/",
    )

    aws_hits = [m for m in aws_markers if m in corpus]
    azure_hits = [m for m in azure_markers if m in corpus]
    mock_hits = [m for m in ("mock_s3_client", "mock_azure_client") if m in corpus]

    ok = bool(aws_hits) and bool(azure_hits) and not mock_hits
    if not ok:
        raise RuntimeError(
            f"Real SDK linkage check failed: aws={aws_hits}, azure={azure_hits}, mocks={mock_hits}"
        )

    return {"status": "passed", "aws_markers": aws_hits, "azure_markers": azure_hits}


def qualify_peers(
    s3: S3SigV4Client,
    s3_bucket: str,
    s3_access_key: str,
    azure: AzureSharedKeyClient,
    azure_container: str,
    azure_endpoint: str,
    azure_account: str,
) -> dict[str, str]:
    status, _, body = s3.create_bucket(s3_bucket)
    if status not in (200, 409):
        raise RuntimeError(f"S3 create_bucket failed: {status} {body!r}")

    probe_key = "qualify/peer-check.bin"
    probe_payload = b"s3-peer-qualify-payload"
    st_put, _, body_put = s3.put_object(s3_bucket, probe_key, probe_payload)
    if st_put not in (200, 201):
        raise RuntimeError(f"S3 probe PUT failed: {st_put} {body_put!r}")
    st_get, _, body_get = s3.get_object(s3_bucket, probe_key)
    if st_get != 200 or body_get != probe_payload:
        raise RuntimeError(f"S3 probe GET mismatch: {st_get}")
    st_del, _, _ = s3.delete_object(s3_bucket, probe_key)
    if st_del not in (200, 204):
        raise RuntimeError(f"S3 probe DELETE failed: {st_del}")

    bad_s3 = S3SigV4Client(s3.scheme + "://" + s3.netloc + s3.base_path, s3.region, s3_access_key, "wrong-secret")
    st_bad_s3, _, _ = bad_s3.head_object(s3_bucket, "missing")
    if st_bad_s3 != 403:
        raise RuntimeError(f"S3 bad credentials expected 403, got {st_bad_s3}")

    az_st, _, az_body = azure.create_container(azure_container)
    if az_st not in (201, 409):
        raise RuntimeError(f"Azurite create_container failed: {az_st} {az_body!r}")

    az_put, _, az_put_body = azure.put_blob(azure_container, probe_key, probe_payload)
    if az_put != 201:
        raise RuntimeError(f"Azurite probe PUT failed: {az_put} {az_put_body!r}")
    az_get, _, az_get_body = azure.get_blob(azure_container, probe_key)
    if az_get != 200 or az_get_body != probe_payload:
        raise RuntimeError(f"Azurite probe GET mismatch: {az_get}")
    az_del, _, _ = azure.delete_blob(azure_container, probe_key)
    if az_del not in (202, 204):
        raise RuntimeError(f"Azurite probe DELETE failed: {az_del}")

    bad_az_key = base64.b64encode(b"\x01" * 64).decode("ascii")
    bad_az = AzureSharedKeyClient(azure_endpoint, azure_account, bad_az_key)
    st_bad_az, _, _ = bad_az.head_blob(azure_container, "missing")
    if st_bad_az != 403:
        raise RuntimeError(f"Azurite bad credentials expected 403, got {st_bad_az}")

    return {"status": "passed", "s3_auth_reject": str(st_bad_s3), "azure_auth_reject": str(st_bad_az)}


def parse_junit_counts(junit_path: Path) -> dict[str, int]:
    root = ET.parse(junit_path).getroot()
    cases = list(root.iter("testcase"))
    if not cases:
        raise ValueError("JUnit XML contains no testcase elements")
    failed = sum(
        c.find("failure") is not None or c.find("error") is not None for c in cases
    )
    skipped = sum(
        c.find("skipped") is not None or c.get("status") in ("notrun", "disabled")
        for c in cases
    )
    return {"tests": len(cases), "failed": failed, "skipped": skipped}


def verify_manifest_objects(
    manifest_path: Path,
    s3: S3SigV4Client,
    s3_bucket: str,
    azure: AzureSharedKeyClient,
    azure_container: str,
) -> list[dict[str, object]]:
    records = [
        json.loads(line)
        for line in manifest_path.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
    if not records:
        raise RuntimeError("Cloud manifest has no object records")

    counts = {
        ("s3", True): 0,
        ("s3", False): 0,
        ("azure", True): 0,
        ("azure", False): 0,
    }
    verified: list[dict[str, object]] = []

    for rec in records:
        backend = rec["backend"]
        key = rec["key"]
        expected_present = bool(rec["expected_present"])
        counts[(backend, expected_present)] = counts.get((backend, expected_present), 0) + 1

        if backend == "s3":
            status, headers, body = s3.get_object(s3_bucket, key)
        elif backend == "azure":
            status, headers, body = azure.get_blob(azure_container, key)
        else:
            raise RuntimeError(f"Unknown backend in manifest: {backend}")

        if expected_present:
            if status != 200:
                raise RuntimeError(f"{backend}:{key} expected 200, got {status}")
            ctype = headers.get("content-type", "")
            if not ctype.startswith("application/dicom"):
                raise RuntimeError(
                    f"{backend}:{key} unexpected content-type: {ctype!r}"
                )
            if len(body) != int(rec["size_bytes"]):
                raise RuntimeError(
                    f"{backend}:{key} size mismatch: {len(body)} != {rec['size_bytes']}"
                )
            if len(body) < 132 or body[128:132] != b"DICM":
                raise RuntimeError(f"{backend}:{key} missing DICOM Part 10 magic")
            actual_sha = hashlib.sha256(body).hexdigest()
            if actual_sha != rec["sha256"]:
                raise RuntimeError(
                    f"{backend}:{key} sha256 mismatch: {actual_sha} != {rec['sha256']}"
                )
            verified.append(
                {
                    "backend": backend,
                    "key": key,
                    "sop_uid": rec["sop_uid"],
                    "status": "verified_present",
                    "http_status": status,
                    "content_type": ctype,
                    "size_bytes": len(body),
                    "sha256": actual_sha,
                }
            )
        else:
            if status != 404:
                raise RuntimeError(f"{backend}:{key} expected 404 absent, got {status}")
            verified.append(
                {
                    "backend": backend,
                    "key": key,
                    "sop_uid": rec["sop_uid"],
                    "status": "verified_absent",
                    "http_status": status,
                }
            )

    for key_pair, count in counts.items():
        if count < 1:
            raise RuntimeError(f"Insufficient manifest coverage for {key_pair}: {count}")
    if counts[("s3", True)] < 2 or counts[("azure", True)] < 2:
        raise RuntimeError(
            f"Expected >= 2 persisted objects per backend, got {counts}"
        )
    return verified


def git_output(repo_root: Path, *args: str) -> str:
    res = subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode == 0:
        return res.stdout.strip()
    return "unknown"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--s3-endpoint", default=DEFAULT_S3_ENDPOINT)
    parser.add_argument("--s3-bucket", default=DEFAULT_S3_BUCKET)
    parser.add_argument("--s3-region", default=DEFAULT_S3_REGION)
    parser.add_argument("--s3-access-key", default=DEFAULT_S3_ACCESS_KEY)
    parser.add_argument("--s3-secret-key", default=DEFAULT_S3_SECRET_KEY)
    parser.add_argument("--azure-endpoint", default=DEFAULT_AZURE_ENDPOINT)
    parser.add_argument("--azure-container", default=DEFAULT_AZURE_CONTAINER)
    parser.add_argument("--azure-account", default=DEFAULT_AZURE_ACCOUNT)
    parser.add_argument("--azure-key", default=DEFAULT_AZURE_KEY)
    parser.add_argument(
        "--evidence-out",
        default=Path("cloud-sdk-evidence.json"),
        type=Path,
    )
    parser.add_argument(
        "--junit-out",
        default=Path("cloud-sdk-junit.xml"),
        type=Path,
    )
    parser.add_argument("--wait-seconds", type=int, default=60)
    args = parser.parse_args(argv)

    repo_root = Path(__file__).resolve().parents[3]
    features_path = repo_root / "validation/dcmtk/features.json"

    s3 = S3SigV4Client(
        args.s3_endpoint, args.s3_region, args.s3_access_key, args.s3_secret_key
    )
    azure = AzureSharedKeyClient(
        args.azure_endpoint, args.azure_account, args.azure_key
    )

    evidence: dict[str, object] = {
        "schema_version": 1,
        "issue": 1324,
        "phase": "phase1-emulators",
        "source_revision": os.environ.get("PACS_SOURCE_REVISION")
        or git_output(repo_root, "rev-parse", "HEAD"),
        "source_digest": os.environ.get("PACS_SOURCE_DIGEST")
        or git_output(repo_root, "rev-parse", "HEAD^{tree}"),
        "manifest_digest": hashlib.sha256(features_path.read_bytes()).hexdigest(),
        "workflow": os.environ.get("GITHUB_WORKFLOW", "local"),
        "run_id": os.environ.get("GITHUB_RUN_ID", ""),
        "run_attempt": os.environ.get("GITHUB_RUN_ATTEMPT", ""),
        "job": os.environ.get("GITHUB_JOB", "local"),
        "peers": {
            "s3": "versity/versitygw:v1.12.0",
            "azure": "mcr.microsoft.com/azure-storage/azurite:3.38.0",
        },
        "checks": {},
        "verified_objects": [],
        "status": "failed",
    }

    with tempfile.TemporaryDirectory(prefix="pacs-cloud-probe-") as tmp:
        manifest_path = Path(tmp) / "cloud-objects.jsonl"
        args.junit_out.parent.mkdir(parents=True, exist_ok=True)
        args.evidence_out.parent.mkdir(parents=True, exist_ok=True)

        try:
            wait_for_peers(s3, args.azure_endpoint, args.wait_seconds)
            evidence["checks"]["peers_ready"] = {"status": "passed"}

            linkage = verify_sdk_linkage(args.binary)
            evidence["checks"]["sdk_linkage"] = linkage

            qual = qualify_peers(
                s3,
                args.s3_bucket,
                args.s3_access_key,
                azure,
                args.azure_container,
                args.azure_endpoint,
                args.azure_account,
            )
            evidence["checks"]["peer_qualification"] = qual

            stamp = str(int(time.time()))
            s3_seed_sop = f"1.2.826.0.1.3680043.10.543.1324.900.{stamp}.1"
            az_seed_sop = f"1.2.826.0.1.3680043.10.543.1324.900.{stamp}.2"

            s3_seed_bytes = build_minimal_dicom_bytes(
                "1.2.826.0.1.3680043.10.543.1324.900",
                "1.2.826.0.1.3680043.10.543.1324.900.1",
                s3_seed_sop,
                "SEED_S3",
                "SEED^S3PEER",
            )
            az_seed_bytes = build_minimal_dicom_bytes(
                "1.2.826.0.1.3680043.10.543.1324.901",
                "1.2.826.0.1.3680043.10.543.1324.901.1",
                az_seed_sop,
                "SEED_AZ",
                "SEED^AZPEER",
            )

            s3_seed_key = f"seed/s3/{s3_seed_sop}.dcm"
            az_seed_key = f"seed/azure/{az_seed_sop}.dcm"
            st1, _, b1 = s3.put_object(
                args.s3_bucket, s3_seed_key, s3_seed_bytes, "application/dicom"
            )
            if st1 not in (200, 201):
                raise RuntimeError(f"Failed seeding S3 object: {st1} {b1!r}")
            st2, _, b2 = azure.put_blob(
                args.azure_container, az_seed_key, az_seed_bytes, "application/dicom"
            )
            if st2 != 201:
                raise RuntimeError(f"Failed seeding Azurite blob: {st2} {b2!r}")

            env = dict(os.environ)
            env.update(
                {
                    "PACS_S3_ENDPOINT": args.s3_endpoint,
                    "PACS_S3_BUCKET": args.s3_bucket,
                    "PACS_S3_REGION": args.s3_region,
                    "PACS_S3_ACCESS_KEY": args.s3_access_key,
                    "PACS_S3_SECRET_KEY": args.s3_secret_key,
                    "PACS_S3_SEED_SOP_UID": s3_seed_sop,
                    "PACS_S3_SEED_PATIENT_ID": "SEED_S3",
                    "PACS_AZURE_ENDPOINT": args.azure_endpoint,
                    "PACS_AZURE_CONTAINER": args.azure_container,
                    "PACS_AZURE_CONNECTION_STRING": (
                        "DefaultEndpointsProtocol=http;"
                        f"AccountName={args.azure_account};"
                        f"AccountKey={args.azure_key};"
                    ),
                    "PACS_AZURE_SEED_SOP_UID": az_seed_sop,
                    "PACS_AZURE_SEED_PATIENT_ID": "SEED_AZ",
                    "PACS_CLOUD_MANIFEST_PATH": str(manifest_path),
                }
            )

            proc = subprocess.run(
                [str(args.binary), "-r", "junit", "-o", str(args.junit_out)],
                env=env,
                capture_output=True,
                text=True,
                timeout=300,
                check=False,
            )
            if proc.stdout:
                sys.stdout.write(proc.stdout)
            if proc.stderr:
                sys.stderr.write(proc.stderr)

            junit = parse_junit_counts(args.junit_out)
            evidence["checks"]["sdk_test_suite"] = {
                "returncode": proc.returncode,
                **junit,
            }
            if proc.returncode != 0 or junit["failed"] != 0 or junit["skipped"] != 0:
                raise RuntimeError(
                    f"cloud_storage_sdk_tests failed: rc={proc.returncode}, junit={junit}"
                )

            verified = verify_manifest_objects(
                manifest_path, s3, args.s3_bucket, azure, args.azure_container
            )
            evidence["verified_objects"] = verified
            evidence["checks"]["independent_object_verification"] = {
                "status": "passed",
                "count": len(verified),
            }
            evidence["status"] = "passed"
        except Exception as exc:
            evidence["error"] = str(exc)
            sys.stderr.write(f"cloud_probe failed: {exc}\n")

        args.evidence_out.write_text(
            json.dumps(evidence, indent=2) + "\n", encoding="utf-8"
        )

    return 0 if evidence["status"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
