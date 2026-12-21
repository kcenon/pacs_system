---
doc_id: "PAC-INTR-005"
doc_title: "Ecosystem Integration"
doc_version: "1.0.0"
doc_date: "2026-12-21"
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
| 0 | common_system | `active` | Foundation interfaces, `Result<T>`, DI, resilience | [Repo](https://github.com/kcenon/common_system) |
| 1 | thread_system | `active` | Thread pools, DAG scheduling, lock-free queues | [Repo](https://github.com/kcenon/thread_system) |
| 1 | container_system | `active` | Type-safe containers and serialization | [Repo](https://github.com/kcenon/container_system) |
| 2 | logger_system | `active` | Async logging, pluggable writers, encryption | [Repo](https://github.com/kcenon/logger_system) |
| 3 | monitoring_system | `active` | Metrics, distributed tracing, health monitoring | [Repo](https://github.com/kcenon/monitoring_system) |
| 3 | database_system | `active` | Multi-backend DAL (PostgreSQL, MySQL, SQLite, MongoDB, Redis) | [Repo](https://github.com/kcenon/database_system) |
| 4 | network_system | `active` | Zero-Asio C++20 networking (TCP/TLS, UDP/DTLS, QUIC, HTTP/1-3, WebSocket, gRPC) | [Repo](https://github.com/kcenon/network_system) |
| 5 | messaging_system | `experimental` | Pub/sub, request/reply, event streaming, pipelines | [Repo](https://github.com/kcenon/messaging_system) |
| 5 | file_trans_system | `active` | Chunk-based streaming file transfer with LZ4 & AES-256-GCM | [Repo](https://github.com/kcenon/file_trans_system) |
| 5 | **pacs_system** *(Current)* | `active` | Native C++20 DICOM PACS (DIMSE, DICOMweb, codecs, IHE) | [Repo](https://github.com/kcenon/pacs_system) |
| 6 | pacs_bridge | `active` | HIS/RIS HL7 v2 / FHIR R4 gateway for PACS | [Repo](https://github.com/kcenon/pacs_bridge) |
| 6 | dicom_viewer | `active` | Headless DICOM server + web viewer (3D/MPR, PACS integration) | [Repo](https://github.com/kcenon/dicom_viewer) |
| Infra | vcpkg-registry | `active` | Public vcpkg custom registry for Core 8 packages | [Repo](https://github.com/kcenon/vcpkg-registry) |
| Infra | dcmtk-docker | `active` | Dockerized DCMTK PACS integration test environment | [Repo](https://github.com/kcenon/dcmtk-docker) |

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
