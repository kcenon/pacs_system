---
doc_id: "PAC-PROJ-002"
doc_title: "Changelog - PACS System"
doc_version: "1.0.0"
doc_date: "2026-04-04"
doc_status: "Deprecated"
project: "pacs_system"
category: "PROJ"
---

> **Deprecated / Archived**: Superseded by the authoritative root [CHANGELOG.md](../../CHANGELOG.md).

# Changelog - PACS System

> **SSOT**: This document is the single source of truth for **Changelog - PACS System**.

> **Language:** **English** | [한국어](CHANGELOG.kr.md)

All notable changes to the PACS System project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

> **Release state:** The only published release is `v0.1.0` (2026-03-13); the root
> [CHANGELOG](../CHANGELOG.md) is authoritative for published package versions. The 0.2.0 and
> 0.1.0 entries below are development milestones recorded before that release, not published
> packages. v1.0 is an unreleased milestone gated by #1095 and #1164.

### Changed
- Documentation standardization (Doxyfile, README, ecosystem docs)
- Consolidate directory layout: `samples/` renamed to `examples/` (5 progressive tutorials) and `examples/` renamed to `tools/` (32 CLI utility binaries) so that the role split matches the ecosystem standard. CMake option names (`PACS_BUILD_EXAMPLES`, `PACS_BUILD_SAMPLES`) are preserved for backward compatibility ([#1139](https://github.com/kcenon/pacs_system/issues/1139))
- Align `cmake/*.cmake` modules with the canonical ecosystem template at `common_system/cmake/template`; pacs-specific modules (`pacs_system-config.cmake.in`, `summary.cmake`) and intentional design divergences are documented in `cmake/DEVIATIONS.md`, and the aligned template version is recorded in `cmake/VERSION` ([#1140](https://github.com/kcenon/pacs_system/issues/1140))

### BREAKING
- Downstream consumers that referenced the old paths (`samples/...` for tutorials or `examples/...` for the CLI utilities) must update to the new locations: tutorials are now under `examples/`, and CLI utility sources live under `tools/`. Build outputs for tutorials moved from `${CMAKE_BINARY_DIR}/samples` to `${CMAKE_BINARY_DIR}/examples` ([#1139](https://github.com/kcenon/pacs_system/issues/1139))

### Documentation
- Confirm canonical namespace is `kcenon::pacs::` across all source, with no remaining `pacs_system::` references; record ecosystem alignment ([#1138](https://github.com/kcenon/pacs_system/issues/1138))
- Document Catch2 test framework retention as an explicit ecosystem exception in README, `docs/ECOSYSTEM.md`, and the master EPIC ([#1141](https://github.com/kcenon/pacs_system/issues/1141))

---

## 0.2.0 development milestone - 2026-02-09 (never tagged or published)

### Added
- **IHE Integration Profiles**: XDS-I.b, AIRA, PIR actor support
- **DICOMweb API**: WADO-RS, STOW-RS, QIDO-RS endpoints
- **Monitoring and Observability**: Metrics collectors, health checks
- **Workflow Services**: Prefetch queue, intelligent caching, routing rules
- **Security Enhancements**: TLS for DICOM associations, input validation
- **Connection Pooling**: Remote node manager with pool-based connections
- **Error Handling**: Comprehensive Result<T> pattern integration

### Changed
- Phase 4 features marked complete (Security, Monitoring, Workflow, Ecosystem Integration)

---

## 0.1.0 development baseline - 2024-12-01 (the published `v0.1.0` tag is dated 2026-03-13)

### Added
- Initial release of PACS System
- **DICOM Core**: Complete Data Element parser/encoder for all 34 Value Representations
- **DICOM Network**: SCP/SCU implementation (C-STORE, C-FIND, C-MOVE, C-GET, C-ECHO)
- **Transfer Syntax**: Implicit/Explicit VR, Little/Big Endian support
- **Multi-Codec Support**: JPEG, JPEG 2000, JPEG-LS, RLE, Uncompressed
- **Storage Backends**: Filesystem and cloud storage (S3/Azure Blob)
- **Database Integration**: DICOM metadata indexing
- **CLI Tools**: Command-line interface for DICOM operations
- **Ecosystem Integration**: Built on network_system, container_system, common_system
- **DICOM Conformance Statement**: Full PS3.x compliance documentation
