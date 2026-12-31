#!/usr/bin/env python3
"""Verify CMake option combinations, test discovery differences, and negative build contracts (#1327)."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

OPTION_PROFILES: dict[str, list[str]] = {
    "minimal-storage": [
        "-DPACS_BUILD_CODECS=OFF",
        "-DPACS_WITH_OPENSSL=OFF",
        "-DPACS_WITH_REST_API=OFF",
    ],
    "codecs-no-tls-no-rest": [
        "-DPACS_BUILD_CODECS=ON",
        "-DPACS_REQUIRE_CODECS=ON",
        "-DPACS_WITH_OPENSSL=OFF",
        "-DPACS_WITH_REST_API=OFF",
    ],
    "full-codecs-tls-rest": [
        "-DPACS_BUILD_CODECS=ON",
        "-DPACS_REQUIRE_CODECS=ON",
        "-DPACS_WITH_OPENSSL=ON",
        "-DPACS_WITH_REST_API=ON",
    ],
}

NEGATIVE_CONTRACTS: list[dict[str, object]] = [
    {
        "id": "require_codecs_with_codecs_off",
        "kind": "configure",
        "cmake_args": [
            "-DPACS_BUILD_CODECS=OFF",
            "-DPACS_REQUIRE_CODECS=ON",
        ],
        "expected_substring": "PACS_REQUIRE_CODECS=ON requires PACS_BUILD_CODECS=ON",
    },
    {
        "id": "require_codecs_missing_openjpeg",
        "kind": "configure",
        "cmake_args": [
            "-DPACS_BUILD_CODECS=ON",
            "-DPACS_REQUIRE_CODECS=ON",
            "-DCMAKE_DISABLE_FIND_PACKAGE_OpenJPEG=TRUE",
            "-DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE",
        ],
        "expected_substring": "PACS_REQUIRE_CODECS is ON, but these codec libraries were not found",
    },
    {
        "id": "release_mock_s3",
        "kind": "configure",
        "cmake_args": [
            "-DCMAKE_BUILD_TYPE=Release",
            "-DPACS_USE_MOCK_S3=ON",
        ],
        "expected_substring": "PACS_USE_MOCK_S3 cannot be enabled in Release builds",
    },
    {
        "id": "release_mock_azure",
        "kind": "configure",
        "cmake_args": [
            "-DCMAKE_BUILD_TYPE=Release",
            "-DPACS_USE_MOCK_AZURE=ON",
        ],
        "expected_substring": "PACS_USE_MOCK_AZURE cannot be enabled in Release builds",
    },
]

DIGITAL_SIGNATURE_TEST_PREFIXES = (
    "DigitalSignature:",
    "SignatureTypes:",
    "SignatureInfo:",
)


def parse_ctest_json(doc: dict[str, object]) -> dict[str, object]:
    """Summarize CTest --show-only=json-v1 output by binary stem and feature marker."""
    tests = doc.get("tests") or []
    names: list[str] = []
    by_binary: dict[str, int] = {}
    digital_signature_tests: list[str] = []

    for entry in tests:
        if not isinstance(entry, dict):
            continue
        name = str(entry.get("name", ""))
        names.append(name)
        cmd = entry.get("command") or []
        binary = Path(str(cmd[0])).stem if cmd else ""
        if binary:
            by_binary[binary] = by_binary.get(binary, 0) + 1
        if name.startswith(DIGITAL_SIGNATURE_TEST_PREFIXES):
            digital_signature_tests.append(name)

    return {
        "total": len(names),
        "web_tests": by_binary.get("web_tests", 0),
        "digital_signature_tests": len(digital_signature_tests),
        "by_binary": dict(sorted(by_binary.items())),
    }


def evaluate_discovery_diff(profile_results: dict[str, dict[str, object]]) -> dict[str, object]:
    """Verify expected discovery differences across minimal, codec-only, and full profiles."""
    errors: list[str] = []
    for profile_name in ("minimal-storage", "codecs-no-tls-no-rest", "full-codecs-tls-rest"):
        info = profile_results.get(profile_name)
        if not info:
            errors.append(f"missing profile result: {profile_name}")
            continue
        discovery = info.get("discovery") or {}
        if int(discovery.get("total", 0)) <= 0:
            errors.append(f"{profile_name}: discovered zero CTest cases")
        if int(info.get("ctest_exit_code", 1)) != 0:
            errors.append(f"{profile_name}: ctest exited {info.get('ctest_exit_code')}")

    if not errors:
        minimal = profile_results["minimal-storage"]["discovery"]
        codecs = profile_results["codecs-no-tls-no-rest"]["discovery"]
        full = profile_results["full-codecs-tls-rest"]["discovery"]

        if minimal["web_tests"] != 0:
            errors.append(f"minimal-storage unexpectedly registered {minimal['web_tests']} web_tests")
        if minimal["digital_signature_tests"] != 0:
            errors.append(
                f"minimal-storage unexpectedly registered {minimal['digital_signature_tests']} digital signature tests"
            )
        if codecs["web_tests"] != 0:
            errors.append(f"codecs-no-tls-no-rest unexpectedly registered {codecs['web_tests']} web_tests")
        if codecs["digital_signature_tests"] != 0:
            errors.append(
                f"codecs-no-tls-no-rest unexpectedly registered {codecs['digital_signature_tests']} digital signature tests"
            )
        if full["web_tests"] <= 0:
            errors.append("full-codecs-tls-rest registered zero web_tests")
        if full["digital_signature_tests"] <= 0:
            errors.append("full-codecs-tls-rest registered zero digital signature tests")
        if full["total"] <= minimal["total"]:
            errors.append(
                f"full-codecs-tls-rest total ({full['total']}) did not exceed minimal-storage ({minimal['total']})"
            )
        if full["total"] <= codecs["total"]:
            errors.append(
                f"full-codecs-tls-rest total ({full['total']}) did not exceed codecs-no-tls-no-rest ({codecs['total']})"
            )

    return {
        "checked": True,
        "passed": not errors,
        "errors": errors,
    }


def _run(cmd: list[str], cwd: Path | None = None, timeout: int = 1800) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )


def _base_cmake_args(
    source_dir: Path,
    build_dir: Path,
    cc: str,
    cxx: str,
    extra_args: list[str],
    use_ccache: bool,
) -> list[str]:
    args = [
        "cmake",
        "-S",
        str(source_dir),
        "-B",
        str(build_dir),
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_COMPILE_WARNING_AS_ERROR=OFF",
        "-DPACS_WARNINGS_AS_ERRORS=OFF",
        "-DPACS_BUILD_TESTS=ON",
        "-DPACS_BUILD_EXAMPLES=OFF",
        "-DPACS_BUILD_STORAGE=ON",
        "-DVCPKG_MANIFEST_MODE=OFF",
    ]
    if cc:
        args.append(f"-DCMAKE_C_COMPILER={cc}")
    if cxx:
        args.append(f"-DCMAKE_CXX_COMPILER={cxx}")
    if use_ccache and shutil.which("ccache"):
        args.extend([
            "-DCMAKE_C_COMPILER_LAUNCHER=ccache",
            "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache",
        ])
    args.extend(extra_args)
    return args


def build_and_test_profile(
    profile_name: str,
    profile_args: list[str],
    source_dir: Path,
    work_dir: Path,
    cc: str,
    cxx: str,
    extra_args: list[str],
    jobs: int,
) -> dict[str, object]:
    """Configure, build, discover CTest cases, and execute CTest for a single option profile."""
    build_dir = work_dir / f"build-{profile_name}"
    if build_dir.exists():
        shutil.rmtree(build_dir)

    configure_cmd = _base_cmake_args(source_dir, build_dir, cc, cxx, extra_args, use_ccache=True) + profile_args
    cfg = _run(configure_cmd)
    result: dict[str, object] = {
        "profile": profile_name,
        "cmake_args": profile_args,
        "build_dir": str(build_dir),
        "configure_exit_code": cfg.returncode,
        "build_exit_code": None,
        "ctest_exit_code": None,
        "discovery": {"total": 0, "web_tests": 0, "digital_signature_tests": 0, "by_binary": {}},
        "status": "failed",
    }
    if cfg.returncode != 0:
        result["error_tail"] = cfg.stdout[-4000:]
        return result

    bld = _run(["cmake", "--build", str(build_dir), "--parallel", str(jobs)], timeout=3600)
    result["build_exit_code"] = bld.returncode
    if bld.returncode != 0:
        result["error_tail"] = bld.stdout[-4000:]
        return result

    disc = _run(["ctest", "--test-dir", str(build_dir), "--show-only=json-v1"], timeout=120)
    if disc.returncode != 0:
        result["error_tail"] = disc.stdout[-4000:]
        return result
    result["discovery"] = parse_ctest_json(json.loads(disc.stdout))

    tst = _run(
        ["ctest", "--test-dir", str(build_dir), "--output-on-failure", "--timeout", "120", "--no-tests=error"],
        timeout=3600,
    )
    result["ctest_exit_code"] = tst.returncode
    if tst.returncode != 0:
        result["error_tail"] = tst.stdout[-4000:]
        return result

    result["status"] = "passed"
    return result


def run_negative_contracts(
    source_dir: Path,
    work_dir: Path,
    cc: str,
    cxx: str,
    extra_args: list[str],
    ctest_build_dir: Path | None,
    contract_ids: list[str] | None = None,
) -> list[dict[str, object]]:
    """Run negative CMake configure and CTest contract checks that must fail explicitly."""
    records: list[dict[str, object]] = []
    for spec in NEGATIVE_CONTRACTS:
        cid = str(spec["id"])
        if contract_ids is not None and cid not in contract_ids:
            continue
        bdir = work_dir / f"neg-{cid}"
        if bdir.exists():
            shutil.rmtree(bdir)
        cmd = _base_cmake_args(source_dir, bdir, cc, cxx, extra_args, use_ccache=False) + list(spec["cmake_args"])
        proc = _run(cmd, timeout=300)
        shutil.rmtree(bdir, ignore_errors=True)
        expected = str(spec["expected_substring"])
        passed = proc.returncode != 0 and expected in proc.stdout
        records.append({
            "id": cid,
            "kind": "configure",
            "exit_code": proc.returncode,
            "expected_substring": expected,
            "matched_expected": expected in proc.stdout,
            "passed": passed,
            "output_tail": proc.stdout[-1500:] if not passed else "",
        })

    if contract_ids is None or "empty_ctest_selection" in contract_ids:
        if ctest_build_dir is not None and ctest_build_dir.exists():
            empty_cmd = [
                "ctest",
                "--test-dir",
                str(ctest_build_dir),
                "--no-tests=error",
                "-R",
                "^definitely_nonexistent_test_1327$",
            ]
            proc = _run(empty_cmd, timeout=60)
            passed = proc.returncode != 0
            records.append({
                "id": "empty_ctest_selection",
                "kind": "ctest",
                "exit_code": proc.returncode,
                "passed": passed,
                "output_tail": proc.stdout[-1000:] if not passed else "",
            })
        else:
            records.append({
                "id": "empty_ctest_selection",
                "kind": "ctest",
                "exit_code": None,
                "passed": False,
                "output_tail": "no built directory available for empty CTest check",
            })
    return records


def _git_revision(source_dir: Path) -> str:
    proc = subprocess.run(
        ["git", "-C", str(source_dir), "rev-parse", "HEAD"],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    return proc.stdout.strip() if proc.returncode == 0 else "unknown"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", type=Path, default=ROOT)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--evidence-out", type=Path)
    parser.add_argument("--cc", default="")
    parser.add_argument("--cxx", default="")
    parser.add_argument("--extra-cmake-arg", action="append", default=[])
    parser.add_argument("--jobs", type=int, default=max(2, min(os.cpu_count() or 2, 4)))
    parser.add_argument("--profiles", nargs="+", choices=list(OPTION_PROFILES), default=list(OPTION_PROFILES))
    parser.add_argument("--negative-contracts", nargs="*", default=None)
    parser.add_argument("--skip-negative", action="store_true")
    parser.add_argument("--keep-builds", action="store_true")
    args = parser.parse_args(argv)

    source_dir = args.source_dir.resolve()
    work_dir = args.work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)

    profile_results: dict[str, dict[str, object]] = {}
    last_good_build: Path | None = None
    for profile_name in args.profiles:
        print(f"=== Option profile: {profile_name} ===", flush=True)
        res = build_and_test_profile(
            profile_name=profile_name,
            profile_args=OPTION_PROFILES[profile_name],
            source_dir=source_dir,
            work_dir=work_dir,
            cc=args.cc,
            cxx=args.cxx,
            extra_args=args.extra_cmake_arg,
            jobs=args.jobs,
        )
        profile_results[profile_name] = res
        print(json.dumps({"profile": profile_name, "status": res["status"], "discovery": res["discovery"]}), flush=True)
        if res["status"] == "passed":
            last_good_build = Path(str(res["build_dir"]))
        elif res.get("error_tail"):
            print(res["error_tail"], file=sys.stderr, flush=True)

    if set(args.profiles) == set(OPTION_PROFILES):
        discovery_diff = evaluate_discovery_diff(profile_results)
    else:
        discovery_diff = {"checked": False, "passed": True, "errors": []}

    if args.skip_negative:
        negative_results: list[dict[str, object]] = []
    else:
        print("=== Negative CMake/CTest contract checks ===", flush=True)
        negative_results = run_negative_contracts(
            source_dir=source_dir,
            work_dir=work_dir,
            cc=args.cc,
            cxx=args.cxx,
            extra_args=args.extra_cmake_arg,
            ctest_build_dir=last_good_build,
            contract_ids=args.negative_contracts if args.negative_contracts else None,
        )
        for rec in negative_results:
            print(json.dumps(rec), flush=True)

    if not args.keep_builds:
        for res in profile_results.values():
            shutil.rmtree(str(res["build_dir"]), ignore_errors=True)

    all_profiles_ok = all(r["status"] == "passed" for r in profile_results.values())
    all_negative_ok = all(bool(r["passed"]) for r in negative_results)
    overall_ok = all_profiles_ok and bool(discovery_diff["passed"]) and all_negative_ok

    evidence = {
        "schema_version": 1,
        "kind": "build-options",
        "source_revision": _git_revision(source_dir),
        "os": platform.system(),
        "arch": platform.machine(),
        "profiles": profile_results,
        "discovery_diff": discovery_diff,
        "negative_contracts": negative_results,
        "status": "passed" if overall_ok else "failed",
    }

    if args.evidence_out:
        args.evidence_out.parent.mkdir(parents=True, exist_ok=True)
        args.evidence_out.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")

    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
