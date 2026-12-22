# pacs_system

## Overview

Modern C++20 PACS (Picture Archiving and Communication System) implementation with
DICOM standard implemented from scratch — zero external DICOM library dependency.
Leverages the kcenon ecosystem for infrastructure (networking, threading, logging,
containers). Currently in Phase 4 (Advanced Services & Production Hardening).

## Architecture

13 library targets organized in layered dependency (6 required, 7 optional) plus umbrella `pacs_system::pacs_system`:

```
pacs_core        - Tags, elements, datasets, Part 10 file I/O, dictionary
pacs_encoding    - VR types, transfer syntaxes, compression codecs
pacs_security    - RBAC, anonymization (PS3.15), digital signatures, TLS
pacs_network     - PDU encode/decode, association state machine, DIMSE, v2 (tcp_facade, reload_tls)
pacs_client      - Job/routing/sync/prefetch/remote node management
pacs_services    - SCP/SCU implementations, SOP class registry, IOD validators
pacs_storage     - File storage, SQLite WAL pool + statement cache, cloud (S3/Azure), HSM
pacs_ai          - AI service connector, result handler (SR/SEG), AIRA
pacs_monitoring  - Health checks, Prometheus metrics
pacs_workflow    - Auto prefetch, task scheduler, study lock
pacs_web         - REST API (Crow), DICOMweb (WADO/STOW/QIDO)
pacs_integration - Adapters to kcenon ecosystem
pacs_ihe_xds     - IHE XDS.b Document Source/Consumer/Registry Query (ITI-18/41/43)
```

Web frontend: `web/` — React + Vite + Tailwind + React Query (separate build).

## Build & Test

```bash
# Quick build
cmake -S . -B build && cmake --build build
cd build && ctest --output-on-failure --timeout 120

# Build script with options
./scripts/build.sh --debug --tests
```

Key CMake options:
- `PACS_BUILD_TESTS` (ON) — Catch2 v3.4.0 unit tests
- `PACS_BUILD_EXAMPLES` (OFF) — CLI tools plus the `module_example` demo (sources under `tools/`; listed in `docs/CLI_REFERENCE.md`)
- `PACS_BUILD_SAMPLES` (OFF) — 5 progressive tutorials (sources under `examples/`)
- `PACS_BUILD_BENCHMARKS` (OFF)
- `PACS_BUILD_STORAGE` (ON) — Requires SQLite3
- `PACS_BUILD_CODECS` (ON) — JPEG, JPEG2000, JPEG-LS, HTJ2K, RLE
- `PACS_REQUIRE_CODECS` (OFF) — Configure fails when libjpeg-turbo, OpenJPEG, CharLS, or OpenJPH is missing (CI codec jobs set it)
- `PACS_WITH_OPENSSL` (ON), `PACS_WITH_REST_API` (ON)
- `PACS_WITH_AWS_SDK` (OFF), `PACS_WITH_AZURE_SDK` (OFF)

Presets: `default`, `debug`, `release`, `asan`, `tsan`, `ubsan`, `ci`, `vcpkg`

CI: Multi-platform (Ubuntu GCC/Clang, macOS, Windows MSVC), coverage, static analysis,
sanitizers, fuzzing, DCMTK interop testing, CVE scan, SBOM.

## Key Patterns

- **DICOM from scratch** — Full SOP class implementations without dcmtk/GDCM dependency
- **SOP classes** — Verification (C-ECHO), CT/MR/US/XA/NM/PET/RT/SR/SEG/MG/CR/SC Storage,
  Patient/Study Root Q/R, Modality Worklist, MPPS, Storage Commitment, Print, UPS, PIR, XDS-I.b
- **Transfer syntaxes** — Implicit/Explicit VR, JPEG Baseline/Lossless, JPEG 2000,
  JPEG-LS, RLE, HTJ2K, HEVC, Frame Deflate, JPEG XL
- **Network pipeline** — PDU -> DIMSE -> Service execution -> Response encode pipeline architecture
- **Association state machine** — Full DICOM Upper Layer association management
- **Result type** — `kcenon::common::Result<T>` throughout

## Ecosystem Position

**Tier 5** — Highest-level application in the kcenon ecosystem.

```
common_system      (Tier 0) [required] — Result<T>, IExecutor, ILogger, IMonitor
container_system   (Tier 1) [required] — DICOM serialization
thread_system      (Tier 1) [required] — Thread pools, DAG scheduling, concurrent queues
logger_system      (Tier 2) [required] — Async logging and audit/OTLP sinks
monitoring_system  (Tier 3) [optional] — Metrics, tracing, health monitoring
database_system    (Tier 3) [optional] — Auto-detected query builder when PACS_BUILD_STORAGE=ON
network_system     (Tier 4) [required] — Zero-Asio TCP/TLS transport (tcp_facade, reload_tls)
pacs_system        (Tier 5)  <-- this project
```

## Dependencies

**Required ecosystem**: common_system, container_system, thread_system, logger_system, network_system (directly discovered in `cmake/dependencies.cmake`)
**Optional ecosystem**: database_system (auto-detected when `PACS_BUILD_STORAGE=ON`), monitoring_system
**Required native**: ICU (charset encoding), SQLite3 >= 3.45.1 (storage)
**Optional native/codecs**: libjpeg-turbo, OpenJPEG, CharLS, libpng, OpenJPH (HTJ2K), OpenSSL >= 3.0, pugixml + libcurl (`pacs_ihe_xds`)
**Fetched**: Catch2 v3.4.0, Crow v1.3.2 (REST API; uses ASIO 1.30.2 internally; `pacs_system` legacy Asio fallback removed in #1349, upstream `network_system` v1.0.0 is Zero-Asio)

## Known Constraints

- Windows `std::min`/`std::max`: Must use `(std::min)(a, b)` parenthesization (Windows.h macros)
- `std::jthread` unavailable on AppleClang; auto-fallback to `std::thread` with `USE_STD_JTHREAD`
- libjpeg-turbo cannot be built via FetchContent (must be system package)
- `PACS_USE_MOCK_S3` prohibited in Release builds (CMake FATAL_ERROR)
- Linux static linking: circular dependency requires `--start-group/--end-group` linker flags
- C++20 modules experimental (CMake 3.28+; CI builds them only with Clang 18 in `modules.yml`; AppleClang cannot)
- UWP/Xbox unsupported
- Test framework: Catch2 (differs from ecosystem's Google Test convention)

## Documentation & Branching Conventions

- **Diagrams**: Active Markdown docs use declarative Light/Dark SVG pairs under `docs/assets/diagrams/`. Do not embed Mermaid blocks in active docs.
- **Doc checks**: Run `python3 scripts/readme_lint.py README.md README.kr.md` and `common_system` `diagram-gen lint` / `doc_audit`.
- **Branching**: Feature PRs squash-merge into `develop`; `develop` promotes to `main` via merge commit (`gh pr merge --merge`). Never direct-push to `main` or `develop`.
