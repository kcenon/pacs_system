---
doc_id: "PAC-INTR-005"
doc_title: "Ecosystem Integration"
doc_version: "1.0.0"
doc_date: "2026-12-22"
doc_status: "Released"
project: "pacs_system"
category: "INTR"
---

# Ecosystem Integration

## Position in kcenon Ecosystem

- **Tier:** 5 (Domain Services & Messaging)
- **Lifecycle Status:** `active`
- **Role:** Native C++20 DICOM PACS implementing DIMSE services, DICOMweb, transfer syntax codecs, storage indexing, and IHE integration profiles without DCMTK or GDCM build dependencies.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/diagrams/ecosystem-self-dark.svg">
  <img src="assets/diagrams/ecosystem-self.svg" alt="pacs_system position in the 14-repository kcenon ecosystem">
</picture>

## Dependencies

| System | Requirement | Purpose |
|--------|-------------|---------|
| [common_system](https://github.com/kcenon/common_system) | Required | Foundation interfaces (`IExecutor`, `ILogger`, `IMonitor`), `Result<T>`, error categories, event bus |
| [thread_system](https://github.com/kcenon/thread_system) | Required | Thread pools, DAG scheduling, and concurrent task queues |
| [container_system](https://github.com/kcenon/container_system) | Required | Type-safe containers and DICOM data serialization |
| [logger_system](https://github.com/kcenon/logger_system) | Required | Async logging and audit/OpenTelemetry integration |
| [network_system](https://github.com/kcenon/network_system) | Required | Zero-Asio C++20 TCP/TLS transport for DICOM networking |
| [database_system](https://github.com/kcenon/database_system) | Optional | Query builder for storage index repositories (`PACS_WITH_DATABASE_SYSTEM`) |
| [monitoring_system](https://github.com/kcenon/monitoring_system) | Optional | Metrics collection, distributed tracing, and health monitoring |

## Dependent Systems

| System | Relationship | How It Uses `pacs_system` |
|--------|--------------|---------------------------|
| [dicom_viewer](https://github.com/kcenon/dicom_viewer) | Required | Core DICOM networking (C-ECHO, C-FIND, C-MOVE, C-STORE) and DICOM data model |
| [pacs_bridge](https://github.com/kcenon/pacs_bridge) | Integrated mode | DICOM Modality Worklist (MWL) and MPPS integration when `BRIDGE_STANDALONE_BUILD=OFF` |
| [dcmtk-docker](https://github.com/kcenon/dcmtk-docker) | Integration test peer | Dockerized DCMTK PACS peer used to verify DIMSE and TLS interoperability |

## All Ecosystem Systems

| Tier | System | Status | Description | Repository |
|------|--------|--------|-------------|------------|
| 0 | common_system | `active` | C++20: Result<T>, IExecutor, ILogger, IMonitor, DI, EventBus | [Repo](https://github.com/kcenon/common_system) |
| 1 | thread_system | `active` | C++20: Thread pools, DAG scheduler, MPMC lock-free queues | [Repo](https://github.com/kcenon/thread_system) |
| 1 | container_system | `active` | C++20: Value containers, Binary/JSON/XML/MsgPack codecs | [Repo](https://github.com/kcenon/container_system) |
| 2 | logger_system | `active` | C++20: Async logging, encrypted rotating sinks, OTLP | [Repo](https://github.com/kcenon/logger_system) |
| 3 | monitoring_system | `active` | C++20: metric_factory, TLS buffers, tracing, health alerts | [Repo](https://github.com/kcenon/monitoring_system) |
| 3 | database_system | `active` | C++20: Unified DAL (PostgreSQL/SQLite/Mongo/Redis), pool | [Repo](https://github.com/kcenon/database_system) |
| 4 | network_system | `active` | C++20: Zero-Asio I/O, OpenSSL 3.5+ TLS, HTTP1-3/QUIC/gRPC | [Repo](https://github.com/kcenon/network_system) |
| 5 | messaging_system | `experimental` | C++20: Pub/sub, task queues, topic routing (ILogger DI) | [Repo](https://github.com/kcenon/messaging_system) |
| 5 | file_trans_system | `active` | C++20: Chunked transfer, LZ4, AES-256-GCM, sliding window | [Repo](https://github.com/kcenon/file_trans_system) |
| 5 | **pacs_system** *(Current)* | `active` | C++20: DICOM DIMSE, DICOMweb, codecs, WAL storage, XDS | [Repo](https://github.com/kcenon/pacs_system) |
| 6 | pacs_bridge | `active` | C++23: HL7 v2 MLLP / FHIR R4 (Subscription) to MWL/MPPS | [Repo](https://github.com/kcenon/pacs_bridge) |
| 6 | dicom_viewer | `active` | C++23: Crow REST/WS + React 18 viewer, RenderSessionManager | [Repo](https://github.com/kcenon/dicom_viewer) |
| Infra | vcpkg-registry | `active` | C++20: Public custom registry for Core 8 kcenon ports | [Repo](https://github.com/kcenon/vcpkg-registry) |
| Infra | dcmtk-docker | `active` | C++17: Debian trixie + DCMTK 3.6.9 5-service PACS peer | [Repo](https://github.com/kcenon/dcmtk-docker) |

## Ecosystem Overview

See [kcenon Ecosystem Overview](https://github.com/kcenon/common_system/blob/main/docs/ECOSYSTEM_OVERVIEW.md) for the complete 14-repository dependency graph, version compatibility matrix, and vcpkg baseline guide.

## Per-system conventions

`pacs_system` deliberately deviates from a small number of ecosystem-wide conventions. Each
deviation is recorded here so that downstream tooling and shared infrastructure can plan
around it explicitly.

| Convention | Ecosystem default | `pacs_system` choice | Rationale | Tracking |
|------------|-------------------|----------------------|-----------|----------|
| Test framework | GoogleTest (per the layout standard documented in `common_system/docs/kcenon-system-layout.md`) | Catch2 v3.4.0 | The pre-existing test corpus is built on Catch2 idioms (`TEST_CASE`, `SECTION`); migrating is high-cost and out of scope for the directory-structure standardization work in Epic [#1137](https://github.com/kcenon/pacs_system/issues/1137). Revisit when the corpus is rewritten or when shared GoogleTest fixture libraries become a concrete dependency. | [#1141](https://github.com/kcenon/pacs_system/issues/1141), master EPIC [kcenon/common_system#657](https://github.com/kcenon/common_system/issues/657) |
| CMake module set | Aligned with the canonical template at `common_system/cmake/template` | Adds `pacs_system-config.cmake.in` and `summary.cmake` on top of the template | pacs-specific install/export and build summary requirements; documented in `cmake/DEVIATIONS.md` and version-pinned in `cmake/VERSION`. | [#1140](https://github.com/kcenon/pacs_system/issues/1140) |

Downstream tooling (e.g. shared GoogleTest fixture libraries, ecosystem-wide test runners
that expect `gtest_discover_tests`) should treat `pacs_system` as an explicit exception
rather than a candidate for automatic inclusion.

Because Catch2 is the actual unit-test framework (fetched via CMake `FetchContent` in
`cmake/testing.cmake`, with every test target linking `Catch2::Catch2WithMain`), the unused
`gtest`/`gmock` declaration was removed from `vcpkg.json` (root manifest and the
`vcpkg-ports/kcenon-pacs-system` port) under [#1179](https://github.com/kcenon/pacs_system/issues/1179).
No build target references GoogleTest; the `testing` vcpkg feature now pulls only `benchmark`.
