---
doc_id: "PAC-ARCH-002"
doc_title: "Architecture Documentation - PACS System"
doc_version: "0.1.4.0"
doc_date: "2026-04-04"
doc_status: "Released"
project: "pacs_system"
category: "ARCH"
---

# Architecture Documentation - PACS System

> **SSOT**: This document is the single source of truth for **Architecture Documentation - PACS System**.

> **Version:** 0.1.4.0
> **Last Updated:** 2026-02-09
> **Language:** **English** | [한국어](ARCHITECTURE.kr.md)

---

## Table of Contents

The CLI SCP transport decision and retained v1 compatibility contract are recorded
in [ADR-004](adr/ADR-004-cli-scp-tcp-transport.md).

- [Design Philosophy](#design-philosophy)
- [Core Principles](#core-principles)
- [System Architecture](#system-architecture)
- [Component Architecture](#component-architecture)
- [Network Architecture](#network-architecture)
- [Data Flow Architecture](#data-flow-architecture)
- [Integration Architecture](#integration-architecture)
- [Thread Model](#thread-model)
- [Error Handling Strategy](#error-handling-strategy)
- [Security Architecture](#security-architecture)
- [C++20 Module Architecture](#c20-module-architecture)
- [Ecosystem Dependencies](#ecosystem-dependencies)

---

## Overview

> **Cross-reference**:
> [API Reference](./API_REFERENCE.md) — DICOM service and network APIs
> [Benchmarks](./BENCHMARKS.md) — DICOM transfer and processing performance
> [CLI Reference](./CLI_REFERENCE.md) — Command-line interface documentation

> **Ecosystem reference**:
> [common_system API](https://github.com/kcenon/common_system/blob/main/docs/API_REFERENCE.md) — Result&lt;T&gt; and IExecutor interfaces
> [network_system Architecture](https://github.com/kcenon/network_system/blob/main/docs/ARCHITECTURE.md) — TCP/TLS transport layer for DICOM
> [container_system API](https://github.com/kcenon/container_system/blob/main/docs/API_REFERENCE.md) — Data serialization for DICOM datasets
> [thread_system Architecture](https://github.com/kcenon/thread_system/blob/main/docs/ARCHITECTURE.md) — Thread pool for concurrent DICOM operations
> [logger_system Architecture](https://github.com/kcenon/logger_system/blob/main/docs/ARCHITECTURE.md) — Logging infrastructure for diagnostics

---

## Design Philosophy

The PACS System is designed around four fundamental principles:

### 1. Ecosystem-First Design

Build upon the proven kcenon ecosystem infrastructure rather than reinventing core components. This maximizes code reuse, ensures consistency, and leverages battle-tested implementations.

**Key Design Decisions:**
- Use network_system for all TCP/TLS operations
- Leverage container_system for data serialization
- Apply thread_system patterns for concurrency
- Adopt Result<T> pattern from common_system

### 2. DICOM Standard Compliance

Implement DICOM protocols according to the official standard (PS3.x) to ensure interoperability with all DICOM-compliant systems.

**Compliance Strategy:**
- Follow PS3.5 (Data Structures and Encoding)
- Follow PS3.7 (Message Exchange)
- Follow PS3.8 (Network Communication)
- Regular conformance testing
- IHE profile conformance (XDS-I.b, AIRA, PIR) -- see [IHE Integration Statement](IHE_INTEGRATION_STATEMENT.md)

### 3. Zero External DICOM Dependencies

> **See also:** [SOUP.md](SOUP.md) for the complete IEC 62304 dependency register with versions, licenses, and safety classifications.

Implement all DICOM functionality from scratch using ecosystem components, eliminating dependency on external DICOM libraries (DCMTK, GDCM).

**Benefits:**
- Complete control over implementation
- No GPL/LGPL license concerns
- Optimized for ecosystem integration
- Full transparency and customizability

### 4. Production-Grade Quality

Maintain the same quality standards as other ecosystem projects:

**Quality Characteristics:**
- RAII Grade A (perfect resource management)
- Zero memory leaks (AddressSanitizer verified)
- Zero data races (ThreadSanitizer verified)
- 80%+ test coverage
- Complete API documentation

---

## Core Principles

### Modularity

The system is organized into loosely coupled modules with clear responsibilities:

```
┌─────────────────────────────────────────────────────────────────┐
│                        Services Layer                            │
│     (Storage SCP, Query/Retrieve SCP, Worklist SCP, MPPS SCP)   │
└────────────────────────────────┬────────────────────────────────┘
                                 │ uses
┌────────────────────────────────▼────────────────────────────────┐
│                        Protocol Layer                            │
│              (DIMSE Messages, PDU, Association)                  │
└────────────────────────────────┬────────────────────────────────┘
                                 │ uses
┌────────────────────────────────▼────────────────────────────────┐
│                          Core Layer                              │
│        (Data Element, Data Set, DICOM File, Dictionary)         │
└────────────────────────────────┬────────────────────────────────┘
                                 │ uses
┌────────────────────────────────▼────────────────────────────────┐
│                       Encoding Layer                             │
│        (VR Types, Transfer Syntax, Implicit/Explicit VR)        │
└────────────────────────────────┬────────────────────────────────┘
                                 │ uses
┌────────────────────────────────▼────────────────────────────────┐
│                      Integration Layer                           │
│    (Container Adapter, Network Adapter, Thread Adapter)         │
└────────────────────────────────┬────────────────────────────────┘
                                 │ uses
┌────────────────────────────────▼────────────────────────────────┐
│                     Ecosystem Foundation                         │
│  (common_system, container_system, network_system, thread_system)│
└─────────────────────────────────────────────────────────────────┘
```

### Extensibility

New DICOM services and SOP classes can be added without modifying existing code:

- Service handlers implement a common interface
- SOP classes registered in dictionary
- Transfer syntaxes pluggable as codecs
- Storage backends implement abstract interface (File, DB, S3/Azure mock — full SDK Phase 5)

### Performance

Optimizations are applied at multiple levels:

1. **Network**: Async I/O via `network_system` (Zero-Asio native OS I/O in v1.0.0; legacy `pacs_system` Asio fallback removed in #1349; ASIO retained for Crow REST API)
2. **Concurrency**: Lock-free queues, thread pools (thread_system)
3. **Serialization**: Binary encoding, zero-copy where possible
4. **Memory**: RAII, smart pointers, memory pooling for PDUs

### Safety

Memory and thread safety enforced through modern C++ idioms:

- RAII for all resources (file handles, sockets, associations)
- Smart pointers (`std::shared_ptr`, `std::unique_ptr`)
- Thread-safe queues from thread_system
- Result<T> for error propagation

---

## System Architecture

### Layer Overview

The layers and the ecosystem libraries beneath them (moved from the README):

```
┌──────────────────────────────────────────────────────────────────────┐
│                            PACS System                               │
├──────────────────────────────────────────────────────────────────────┤
│  ┌──────────┐ ┌──────────┐ ┌─────────┐ ┌──────────┐ ┌───────────┐  │
│  │ REST API │ │ DICOMweb │ │ Web UI  │ │ AI Svc   │ │ Workflow  │  │
│  │ (Crow)   │ │ WADO/STOW│ │ (React) │ │Connector │ │ Scheduler │  │
│  └────┬─────┘ └────┬─────┘ └────┬────┘ └────┬─────┘ └─────┬─────┘  │
│       └─────────────┼───────────┼───────────┼──────────────┘        │
│  ┌──────────────────▼───────────▼───────────▼────────────────────┐  │
│  │  IHE Actors (XDS.b Source / Consumer / Registry Query + ATNA) │  │
│  └──────────────────────────────┬────────────────────────────────┘  │
│  ┌──────────────────────────────▼────────────────────────────────┐  │
│  │  Services (Storage/Query/Retrieve/Worklist/MPPS/Commit/Print) │  │
│  └──────────────────────────────┬────────────────────────────────┘  │
│  ┌──────────────────────────────▼────────────────────────────────┐  │
│  │  Network (PDU/Association/DIMSE) + Security (RBAC/TLS/Anon)   │  │
│  └──────────────────────────────┬────────────────────────────────┘  │
│  ┌──────────────────────────────▼────────────────────────────────┐  │
│  │  Core (Tag/Element/Dataset/File) + Encoding (VR/Codecs/SIMD)  │  │
│  └──────────────────────────────┬────────────────────────────────┘  │
│  ┌─────────────┐  ┌─────────────┴──────────┐  ┌─────────────────┐  │
│  │  Storage    │  │  Client Module         │  │  Monitoring     │  │
│  │  (DB/File/  │  │  (Job/Route/Sync/      │  │  (Health/       │  │
│  │   S3/Azure) │  │   Prefetch/RemoteNode) │  │   Metrics)      │  │
│  └──────┬──────┘  └────────────────────────┘  └─────────────────┘  │
├─────────┼────────────────────────────────────────────────────────────┤
│         │             Integration Adapters + DI                      │
│  container │ network │ thread │ logger │ monitoring                  │
├─────────┼────────────────────────────────────────────────────────────┤
│         │              kcenon Ecosystem                               │
│  common_system │ container_system │ thread_system │ network_system   │
│  logger_system │ monitoring_system │ database_system (opt)           │
└──────────────────────────────────────────────────────────────────────┘
```

### High-Level Architecture

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              PACS System                                     │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                         Service Providers                               │ │
│  │                                                                         │ │
│  │  ┌─────────────┐  ┌─────────────┐  ┌─────────────┐  ┌─────────────────┐│ │
│  │  │   Storage   │  │   Query/    │  │  Worklist   │  │      MPPS       ││ │
│  │  │     SCP     │  │  Retrieve   │  │     SCP     │  │      SCP        ││ │
│  │  │             │  │     SCP     │  │             │  │                 ││ │
│  │  │ • C-STORE   │  │ • C-FIND    │  │ • C-FIND    │  │ • N-CREATE      ││ │
│  │  │ • Store     │  │ • C-MOVE    │  │ • Scheduled │  │ • N-SET         ││ │
│  │  │   Commit    │  │ • C-GET     │  │   Procedure │  │ • Status Track  ││ │
│  │  └──────┬──────┘  └──────┬──────┘  └──────┬──────┘  └────────┬────────┘│ │
│  │         │                │                │                  │         │ │
│  └─────────┼────────────────┼────────────────┼──────────────────┼─────────┘ │
│            │                │                │                  │           │
│  ┌─────────▼────────────────▼────────────────▼──────────────────▼─────────┐ │
│  │                      DIMSE Message Handler                              │ │
│  │                                                                         │ │
│  │  ┌─────────────────────────────────────────────────────────────────┐   │ │
│  │  │                    Message Dispatcher                            │   │ │
│  │  │  • C-ECHO Handler      • C-STORE Handler    • C-FIND Handler    │   │ │
│  │  │  • C-MOVE Handler      • C-GET Handler      • N-CREATE Handler  │   │ │
│  │  │  • N-SET Handler       • N-GET Handler      • N-EVENT Handler   │   │ │
│  │  └─────────────────────────────────────────────────────────────────┘   │ │
│  └─────────────────────────────────┬───────────────────────────────────────┘ │
│                                    │                                         │
│  ┌─────────────────────────────────▼───────────────────────────────────────┐ │
│  │                    Association Manager                                   │ │
│  │                                                                          │ │
│  │  ┌────────────────┐  ┌────────────────┐  ┌──────────────────────────┐  │ │
│  │  │  State Machine │  │  Presentation  │  │   PDU Encoder/Decoder   │  │ │
│  │  │                │  │    Context     │  │                          │  │ │
│  │  │  13-state FSM  │  │   Negotiation  │  │  • A-ASSOCIATE-RQ/AC/RJ │  │ │
│  │  │  per PS3.8     │  │                │  │  • P-DATA-TF             │  │ │
│  │  │                │  │                │  │  • A-RELEASE-RQ/RP       │  │ │
│  │  │                │  │                │  │  • A-ABORT               │  │ │
│  │  └────────────────┘  └────────────────┘  └──────────────────────────┘  │ │
│  └─────────────────────────────────┬───────────────────────────────────────┘ │
│                                    │                                         │
│  ┌─────────────────────────────────▼───────────────────────────────────────┐ │
│  │                      Network Transport Layer                             │ │
│  │                    (network_system integration)                          │ │
│  │                                                                          │ │
│  │  ┌────────────────┐  ┌────────────────┐  ┌──────────────────────────┐  │ │
│  │  │ TCP Server     │  │ TCP Client     │  │   Session Manager        │  │ │
│  │  │ (Port 11112)   │  │ (SCU Mode)     │  │                          │  │ │
│  │  └────────────────┘  └────────────────┘  └──────────────────────────┘  │ │
│  └─────────────────────────────────────────────────────────────────────────┘ │
│                                                                              │
├──────────────────────────────────────────────────────────────────────────────┤
│                            Storage Subsystem                                 │
│                                                                              │
│  ┌────────────────────────────┐  ┌────────────────────────────────────────┐ │
│  │      File Storage          │  │           Index Database               │ │
│  │                            │  │                                        │ │
│  │  • Hierarchical structure  │  │  • Patient/Study/Series/Image index   │ │
│  │  • Atomic operations       │  │  • Fast attribute lookup              │ │
│  │  • Duplicate detection     │  │  • SQLite backend                     │ │
│  └────────────────────────────┘  └────────────────────────────────────────┘ │
└──────────────────────────────────────────────────────────────────────────────┘
```

### Deployment Architecture

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           Deployment Options                                 │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                              │
│  Option 1: Single Instance                                                   │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                         PACS Server                                     │ │
│  │  ┌─────────────────┐  ┌─────────────────┐  ┌──────────────────────────┐│ │
│  │  │  Storage SCP    │  │  Q/R SCP        │  │  Storage Backend         ││ │
│  │  │  Port 11112     │  │  Port 11112     │  │  /data/dicom             ││ │
│  │  └─────────────────┘  └─────────────────┘  └──────────────────────────┘│ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                                                              │
│  Option 2: Distributed (Future)                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                                                                         │ │
│  │  ┌─────────────────┐  ┌─────────────────┐  ┌─────────────────────────┐ │ │
│  │  │  Storage Node 1 │  │  Storage Node 2 │  │  Query Node             │ │ │
│  │  │  Port 11112     │  │  Port 11112     │  │  Port 11113             │ │ │
│  │  └────────┬────────┘  └────────┬────────┘  └────────────┬────────────┘ │ │
│  │           │                    │                        │              │ │
│  │           └────────────────────┼────────────────────────┘              │ │
│  │                                │                                        │ │
│  │                    ┌───────────▼───────────┐                           │ │
│  │                    │   Shared Storage      │                           │ │
│  │                    │   (NFS/S3)            │                           │ │
│  │                    └───────────────────────┘                           │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────────────────────────────────┘
```

---

## Component Architecture

### Core Module

The core module provides fundamental DICOM data structures:

```
┌─────────────────────────────────────────────────────────────────┐
│                          Core Module                             │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                      dicom_element                           ││
│  │                                                              ││
│  │  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────────┐ ││
│  │  │   Tag    │  │    VR    │  │  Length  │  │    Value     │ ││
│  │  │ (4 bytes)│  │ (2 bytes)│  │ (2/4 b)  │  │  (variable)  │ ││
│  │  └──────────┘  └──────────┘  └──────────┘  └──────────────┘ ││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                      dicom_dataset                           ││
│  │                                                              ││
│  │  • Ordered map of Tag → DicomElement                        ││
│  │  • O(log n) lookup by tag                                   ││
│  │  • Iterator support (tag order)                             ││
│  │  • Sequence (SQ) nesting                                    ││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                       dicom_file                             ││
│  │                                                              ││
│  │  ┌──────────────────┐  ┌─────────────────┐  ┌─────────────┐ ││
│  │  │  Preamble (128)  │  │  DICM Prefix    │  │  Meta Info  │ ││
│  │  └──────────────────┘  └─────────────────┘  └─────────────┘ ││
│  │                                                              ││
│  │  ┌─────────────────────────────────────────────────────────┐││
│  │  │                    Data Set                              │││
│  │  └─────────────────────────────────────────────────────────┘││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                    dicom_dictionary                          ││
│  │                                                              ││
│  │  • Compile-time tag constants                               ││
│  │  • Tag → (VR, Name, VM) lookup                              ││
│  │  • Private tag registration                                 ││
│  └─────────────────────────────────────────────────────────────┘│
└─────────────────────────────────────────────────────────────────┘
```

### Encoding Module

The encoding module handles VR encoding and Transfer Syntax:

```
┌─────────────────────────────────────────────────────────────────┐
│                        Encoding Module                           │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                        vr_types                              ││
│  │                                                              ││
│  │  enum class vr_type {                                       ││
│  │      AE, AS, AT, CS, DA, DS, DT, FL, FD, IS, LO, LT,       ││
│  │      OB, OD, OF, OL, OW, PN, SH, SL, SQ, SS, ST, TM,       ││
│  │      UI, UL, UN, US, UT                                     ││
│  │  };                                                         ││
│  │                                                              ││
│  │  • VR classification (string, numeric, binary, sequence)   ││
│  │  • VR constraints (max length, padding character)          ││
│  │  • VR to container type mapping                            ││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                    transfer_syntax                           ││
│  │                                                              ││
│  │  class transfer_syntax {                                    ││
│  │      uid: string                                            ││
│  │      is_implicit_vr: bool                                   ││
│  │      is_little_endian: bool                                 ││
│  │      is_encapsulated: bool                                  ││
│  │  };                                                         ││
│  │                                                              ││
│  │  Static factory methods:                                    ││
│  │  • implicit_vr_little_endian()                              ││
│  │  • explicit_vr_little_endian()                              ││
│  │  • explicit_vr_big_endian()                                 ││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                      VR Codecs                               ││
│  │                                                              ││
│  │  ┌──────────────────┐  ┌──────────────────────────────────┐ ││
│  │  │ implicit_vr_codec│  │      explicit_vr_codec           │ ││
│  │  │                  │  │                                  │ ││
│  │  │ • No VR field    │  │ • 2-byte VR field                │ ││
│  │  │ • 4-byte length  │  │ • 2 or 4-byte length             │ ││
│  │  │ • Lookup VR      │  │ • VR in stream                   │ ││
│  │  └──────────────────┘  └──────────────────────────────────┘ ││
│  └─────────────────────────────────────────────────────────────┘│
└─────────────────────────────────────────────────────────────────┘
```

### Network Module

The network module implements DICOM Upper Layer Protocol:

```
┌─────────────────────────────────────────────────────────────────┐
│                        Network Module                            │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                         PDU Layer                            ││
│  │                                                              ││
│  │  ┌─────────────┐ ┌─────────────┐ ┌─────────────────────────┐││
│  │  │ pdu_encoder │ │ pdu_decoder │ │     PDU Types           │││
│  │  │             │ │             │ │                         │││
│  │  │ • serialize │ │ • parse     │ │ • A-ASSOCIATE-RQ (0x01) │││
│  │  │   to bytes  │ │   from      │ │ • A-ASSOCIATE-AC (0x02) │││
│  │  │             │ │   bytes     │ │ • A-ASSOCIATE-RJ (0x03) │││
│  │  │             │ │             │ │ • P-DATA-TF (0x04)      │││
│  │  │             │ │             │ │ • A-RELEASE-RQ (0x05)   │││
│  │  │             │ │             │ │ • A-RELEASE-RP (0x06)   │││
│  │  │             │ │             │ │ • A-ABORT (0x07)        │││
│  │  └─────────────┘ └─────────────┘ └─────────────────────────┘││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                      DIMSE Layer                             ││
│  │                                                              ││
│  │  ┌──────────────────────────────────────────────────────────┐││
│  │  │                 dimse_message                             │││
│  │  │                                                           │││
│  │  │  ┌────────────┐  ┌────────────┐  ┌──────────────────────┐│││
│  │  │  │ Command Set│  │   Data Set │  │   Message Types      ││││
│  │  │  │            │  │ (optional) │  │                      ││││
│  │  │  │ • Command  │  │            │  │ • C-ECHO-RQ/RSP      ││││
│  │  │  │ • Message ID│  │            │  │ • C-STORE-RQ/RSP    ││││
│  │  │  │ • SOP Class │  │            │  │ • C-FIND-RQ/RSP     ││││
│  │  │  │ • Status    │  │            │  │ • C-MOVE-RQ/RSP     ││││
│  │  │  └────────────┘  └────────────┘  │ • C-GET-RQ/RSP       ││││
│  │  │                                  │ • N-CREATE-RQ/RSP    ││││
│  │  │                                  │ • N-SET-RQ/RSP       ││││
│  │  │                                  └──────────────────────┘│││
│  │  └──────────────────────────────────────────────────────────┘││
│  └─────────────────────────────────────────────────────────────┘│
│                                                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │                   Association Manager                        ││
│  │                                                              ││
│  │  ┌──────────────────────────────────────────────────────────┐││
│  │  │                  association                              │││
│  │  │                                                           │││
│  │  │  State Machine (13 states per PS3.8 Sta1-Sta13):          │││
│  │  │                                                           │││
│  │  │  Sta1 ─► Sta4 ─► Sta5 ─► Sta6 ─► Sta7 ─► Sta1           │││
│  │  │  (Idle) (Await) (Await)  (Est.)  (Await)  (Idle)          │││
│  │  │  Sta2,Sta3: Transport open / A-ASSOC wait                 │││
│  │  │  Sta8-Sta13: Release collision / error states              │││
│  │  │                                                           │││
│  │  │  Methods:                                                 │││
│  │  │  • connect()      - Initiate association (SCU)           │││
│  │  │  • accept()       - Accept association (SCP)             │││
│  │  │  • release()      - Graceful release                     │││
│  │  │  • abort()        - Immediate abort                      │││
│  │  │  • send_dimse()   - Send DIMSE message                   │││
│  │  │  • receive_dimse()- Receive DIMSE message                │││
│  │  └──────────────────────────────────────────────────────────┘││
│  └─────────────────────────────────────────────────────────────┘│
└─────────────────────────────────────────────────────────────────┘
```

---

## Network Architecture

### DICOM Communication Flow

```
┌────────────────┐                              ┌────────────────┐
│      SCU       │                              │      SCP       │
│  (Modality)    │                              │    (PACS)      │
└───────┬────────┘                              └───────┬────────┘
        │                                               │
        │  1. TCP Connection                            │
        │──────────────────────────────────────────────►│
        │                                               │
        │  2. A-ASSOCIATE-RQ                            │
        │  [Called AE, Calling AE, Contexts]           │
        │──────────────────────────────────────────────►│
        │                                               │
        │  3. A-ASSOCIATE-AC                            │
        │  [Accepted Contexts]                          │
        │◄──────────────────────────────────────────────│
        │                                               │
        │  4. P-DATA-TF (C-STORE-RQ Command)           │
        │──────────────────────────────────────────────►│
        │                                               │
        │  5. P-DATA-TF (C-STORE-RQ Data Set)          │
        │──────────────────────────────────────────────►│
        │                                               │
        │  6. P-DATA-TF (C-STORE-RSP)                  │
        │  [Status: Success]                            │
        │◄──────────────────────────────────────────────│
        │                                               │
        │  7. A-RELEASE-RQ                              │
        │──────────────────────────────────────────────►│
        │                                               │
        │  8. A-RELEASE-RP                              │
        │◄──────────────────────────────────────────────│
        │                                               │
        │  9. TCP Close                                 │
        │──────────────────────────────────────────────►│
        │                                               │
```

### Multi-Association Architecture

```
┌─────────────────────────────────────────────────────────────────┐
│                      PACS Server                                 │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                  Accept Worker (Port 11112)                │  │
│  │            (detail::accept_worker → thread_base)           │  │
│  └────────────────────────────┬──────────────────────────────┘  │
│                               │                                  │
│                               │ New Connection                   │
│                               ▼                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                  Session Manager                           │  │
│  │                                                            │  │
│  │  ┌────────────┐  ┌────────────┐  ┌────────────┐           │  │
│  │  │ Session 1  │  │ Session 2  │  │ Session N  │  ...      │  │
│  │  │            │  │            │  │            │           │  │
│  │  │ Assoc ID:1 │  │ Assoc ID:2 │  │ Assoc ID:N │           │  │
│  │  │ AE: CT_01  │  │ AE: MR_02  │  │ AE: CR_03  │           │  │
│  │  │ State: Est │  │ State: Est │  │ State: Rel │           │  │
│  │  └────────────┘  └────────────┘  └────────────┘           │  │
│  └────────────────────────────┬──────────────────────────────┘  │
│                               │                                  │
│                               │ DIMSE Messages                   │
│                               ▼                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                  Worker Thread Pool                        │  │
│  │            (integration::thread_adapter singleton)         │  │
│  │                                                            │  │
│  │  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐  │  │
│  │  │ Worker 1 │  │ Worker 2 │  │ Worker 3 │  │ Worker N │  │  │
│  │  └──────────┘  └──────────┘  └──────────┘  └──────────┘  │  │
│  │                                                            │  │
│  │  • Fire-and-forget task submission                        │  │
│  │  • Priority-based scheduling (critical/high/normal/low)   │  │
│  │  • Automatic thread lifecycle management                   │  │
│  └───────────────────────────────────────────────────────────┘  │
└─────────────────────────────────────────────────────────────────┘
```

### Pipeline Architecture (Issue #517)

The 6-stage I/O pipeline provides high-throughput DICOM operation processing:

```
┌─────────────────────────────────────────────────────────────────┐
│                    Pipeline Coordinator                          │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  Stage 1: Network I/O (Receive)     ← 4 workers (low latency)   │
│           │ [Queue 1: PDU Bytes]                                 │
│           ▼                                                      │
│  Stage 2: PDU Decode                ← 2 workers                  │
│           │ [Queue 2: Decoded PDU]                               │
│           ▼                                                      │
│  Stage 3: DIMSE Processing          ← 2 workers                  │
│           │ [Queue 3: Service Request]                           │
│           ▼                                                      │
│  Stage 4: Storage/Query Execution   ← 8 workers (blocking OK)    │
│           │ [Queue 4: Service Result]                            │
│           ▼                                                      │
│  Stage 5: Response Encoding         ← 2 workers                  │
│           │ [Queue 5: Encoded PDU]                               │
│           ▼                                                      │
│  Stage 6: Network I/O (Send)        ← 4 workers (low latency)   │
│                                                                  │
└─────────────────────────────────────────────────────────────────┘
```

**Pipeline Components:**

| Component | File | Description |
|-----------|------|-------------|
| `pipeline_coordinator` | `pipeline_coordinator.hpp` | Manages stage thread pools and job routing |
| `pipeline_metrics` | `metrics/pipeline_metrics.hpp` | Atomic metrics for throughput monitoring |
| `pipeline_adapter` | `pipeline_adapter.hpp` | Bridges pipeline with existing components |

**Job Types:**

| Stage | Job Class | Purpose |
|-------|-----------|---------|
| 1 | `receive_network_io_job` | Receive PDU bytes from network |
| 2 | `pdu_decode_job` | Decode PDU into structured data |
| 3 | `dimse_process_job` | Route DIMSE messages to handlers |
| 4 | `storage_query_exec_job` | Execute C-STORE/C-FIND/C-GET/C-MOVE |
| 5 | `response_encode_job` | Encode responses into PDU format |
| 6 | `send_network_io_job` | Send PDU bytes over network |

**Performance Targets:**

| Metric | Current | Target |
|--------|---------|--------|
| C-ECHO throughput | 89,964 msg/s | 150,000+ msg/s |
| C-STORE throughput | 31,759 store/s | 50,000+ store/s |
| Concurrent connections | 100+ | 500+ |
| P99 latency (C-ECHO) | - | <= 5ms |

---

## Data Flow Architecture

### Storage Flow (C-STORE)

```
┌─────────────────────────────────────────────────────────────────┐
│                     C-STORE Data Flow                            │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  Modality                                                        │
│     │                                                            │
│     │ C-STORE-RQ                                                 │
│     ▼                                                            │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  1. PDU Decode                                               ││
│  │     • Parse P-DATA-TF PDUs                                   ││
│  │     • Reassemble DIMSE fragments                             ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  2. DIMSE Parse                                              ││
│  │     • Parse Command Set                                      ││
│  │     • Parse Data Set (image data)                            ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  3. Validation                                               ││
│  │     • Verify SOP Class                                       ││
│  │     • Check mandatory attributes                             ││
│  │     • Validate Transfer Syntax                               ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  4. Duplicate Check                                          ││
│  │     • Query index for SOP Instance UID                       ││
│  │     • Handle duplicate policy (reject/replace)               ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  5. Storage                                                  ││
│  │     • Write DICOM file to storage                            ││
│  │     • Update index database                                  ││
│  │     • (Atomic transaction)                                   ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  6. Response                                                 ││
│  │     • Build C-STORE-RSP                                      ││
│  │     • Status: Success (0x0000)                               ││
│  │     • Send via PDU Encoder                                   ││
│  └─────────────────────────────────────────────────────────────┘│
│                               │                                  │
│                               ▼                                  │
│                           Modality                               │
└─────────────────────────────────────────────────────────────────┘
```

### Query Flow (C-FIND)

```
┌─────────────────────────────────────────────────────────────────┐
│                      C-FIND Data Flow                            │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  Viewer                                                          │
│     │                                                            │
│     │ C-FIND-RQ (Query: PatientName=Doe*)                       │
│     ▼                                                            │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  1. Parse Query                                              ││
│  │     • Extract query level (PATIENT/STUDY/SERIES/IMAGE)      ││
│  │     • Parse matching keys                                    ││
│  │     • Parse return keys                                      ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  2. Build SQL Query                                          ││
│  │     • Map DICOM attributes to database columns              ││
│  │     • Handle wildcards (*, ?)                                ││
│  │     • Apply range queries (dates)                            ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  3. Execute Query                                            ││
│  │     • Run optimized SQL                                      ││
│  │     • Apply limit (max matches)                              ││
│  │     • Stream results                                         ││
│  └────────────────────────────┬────────────────────────────────┘│
│                               ▼                                  │
│  ┌─────────────────────────────────────────────────────────────┐│
│  │  4. Send Results                                             ││
│  │     • For each match:                                        ││
│  │         • Build C-FIND-RSP (Status: Pending)                ││
│  │         • Include matching attributes                        ││
│  │         • Send to viewer                                     ││
│  │     • Final C-FIND-RSP (Status: Success)                    ││
│  └─────────────────────────────────────────────────────────────┘│
│                               │                                  │
│                               ▼                                  │
│                            Viewer                                │
└─────────────────────────────────────────────────────────────────┘
```

---

## Integration Architecture

### Ecosystem Integration Map

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                        Ecosystem Integration                                 │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                           pacs_system                                   │ │
│  │                                                                         │ │
│  │  ┌─────────────────────────────────────────────────────────────────┐   │ │
│  │  │                    Integration Layer                             │   │ │
│  │  │                                                                  │   │ │
│  │  │  ┌──────────────────┐  ┌──────────────────┐  ┌────────────────┐ │   │ │
│  │  │  │ container_adapter │  │ network_adapter  │  │ thread_adapter │ │   │ │
│  │  │  │                   │  │                  │  │                │ │   │ │
│  │  │  │ • VR to value    │  │ • TCP server     │  │ • Job queues   │ │   │ │
│  │  │  │ • Serialization  │  │ • TLS support    │  │ • Async tasks  │ │   │ │
│  │  │  │ • SQ handling    │  │ • Sessions       │  │ • Cancellation │ │   │ │
│  │  │  └────────┬─────────┘  └────────┬─────────┘  └───────┬────────┘ │   │ │
│  │  │           │                     │                     │         │   │ │
│  │  └───────────┼─────────────────────┼─────────────────────┼─────────┘   │ │
│  └──────────────┼─────────────────────┼─────────────────────┼─────────────┘ │
│                 │                     │                     │               │
│                 ▼                     ▼                     ▼               │
│  ┌──────────────────────┐ ┌──────────────────────┐ ┌──────────────────────┐ │
│  │   container_system   │ │    network_system    │ │    thread_system     │ │
│  │                      │ │                      │ │                      │ │
│  │  • value_container   │ │  • messaging_server  │ │  • thread_pool       │ │
│  │  • Binary serialize  │ │  • messaging_client  │ │  • job_queue         │ │
│  │  • Type-safe values  │ │  • messaging_session │ │  • cancellation      │ │
│  │  • SIMD acceleration │ │  • TLS/SSL           │ │  • lock-free         │ │
│  └──────────────────────┘ └──────────────────────┘ └──────────────────────┘ │
│                 │                     │                     │               │
│                 ▼                     ▼                     ▼               │
│  ┌──────────────────────────────────────────────────────────────────────┐  │
│  │                          common_system                                │  │
│  │                                                                       │  │
│  │  • Result<T> pattern           • Error code registry                  │  │
│  │  • IExecutor interface         • Event bus                            │  │
│  └──────────────────────────────────────────────────────────────────────┘  │
│                                                                              │
│  ┌──────────────────────┐  ┌──────────────────────┐  ┌──────────────────────┐  │
│  │    logger_system     │  │  monitoring_system   │  │  database_system    │  │
│  │                      │  │                      │  │    (Optional)       │  │
│  │  • Async logging     │  │  • Performance       │  │  • Query builder    │  │
│  │  • Audit trail       │  │    metrics           │  │  • SQL injection    │  │
│  │  • Multiple writers  │  │  • Health checks     │  │    protection       │  │
│  │  • HIPAA compliance  │  │  • Distributed trace │  │  • Parameterized    │  │
│  └──────────────────────┘  └──────────────────────┘  └──────────────────────┘  │
└─────────────────────────────────────────────────────────────────────────────┘
```

---

## Thread Model

### Threading Architecture

The DICOM server uses a multi-tiered threading model that leverages the ecosystem's
`thread_system` for efficient task scheduling and lifecycle management:

- **Accept Worker**: Inherits from `thread_base` for connection acceptance with
  proper lifecycle management (start/stop, cancellation token).
- **Association Workers**: Use `thread_adapter::submit_fire_and_forget()` for
  DIMSE message processing, eliminating per-association thread management overhead.

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                          Thread Model                                        │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                         Main Thread                                     │ │
│  │                                                                         │ │
│  │  • Configuration loading                                               │ │
│  │  • Service initialization                                              │ │
│  │  • Signal handling                                                     │ │
│  │  • Graceful shutdown orchestration                                     │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                     Accept Worker Thread                                │ │
│  │              (detail::accept_worker → thread_base)                      │ │
│  │                                                                         │ │
│  │  • Listens on configured port (default 11112)                          │ │
│  │  • Periodic maintenance callbacks (idle timeout checks)                │ │
│  │  • Graceful shutdown via thread_base lifecycle                         │ │
│  │  • Wake interval configurable (default 100ms)                          │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                      │                                       │
│                                      │ New Associations                      │
│                                      ▼                                       │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                  Worker Thread Pool (Singleton)                         │ │
│  │             (integration::thread_adapter → thread_pool)                 │ │
│  │                                                                         │ │
│  │  ┌──────────────┐  ┌──────────────┐  ┌──────────────┐                  │ │
│  │  │  Worker 1    │  │  Worker 2    │  │  Worker N    │                  │ │
│  │  │              │  │              │  │              │                  │ │
│  │  │ • C-STORE    │  │ • C-FIND     │  │ • C-MOVE     │                  │ │
│  │  │   handling   │  │   handling   │  │   handling   │                  │ │
│  │  └──────────────┘  └──────────────┘  └──────────────┘                  │ │
│  │                                                                         │ │
│  │  Key Features:                                                          │ │
│  │  • Fire-and-forget task submission (no thread join needed)             │ │
│  │  • Priority scheduling: critical > high > normal > low                 │ │
│  │  • Thread reuse across associations                                    │ │
│  │  • Lock-free job queue (thread_system::job_queue)                      │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                      Storage Thread Pool                                │ │
│  │                                                                         │ │
│  │  ┌──────────────┐  ┌──────────────┐                                    │ │
│  │  │  Storage 1   │  │  Storage 2   │                                    │ │
│  │  │              │  │              │                                    │ │
│  │  │ • File I/O   │  │ • DB Index   │                                    │ │
│  │  └──────────────┘  └──────────────┘                                    │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                       Logger Thread                                     │ │
│  │                  (logger_system async)                                  │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────────────────────────────────┘
```

---

## Error Handling Strategy

### Error Propagation

All errors are propagated using the Result<T> pattern from common_system:

```cpp
// PACS error codes (-700 to -799), Service codes (-800 to -899)
namespace pacs::error_codes {
    constexpr int pacs_base = -700;

    // DICOM File Errors (-700 to -719)
    constexpr int file_not_found = pacs_base - 0;       // -700
    constexpr int invalid_dicom_file = pacs_base - 3;   // -703
    // ... (see result.hpp for complete list)

    constexpr int service_base = -800;
    // C-STORE service errors (-800 to -819)
    constexpr int store_handler_not_set = service_base - 0; // -800
}

// Error handling example
auto result = dicom_file::read("/path/to/file.dcm");
if (result.is_err()) {
    const auto& error = result.error();
    log_error("Read failed: {} (code: {})", error.message, error.code);
    return result; // Propagate error
}

// Success path
auto& file = result.value();
```

### Error Categories

**PACS-specific error codes (-700 to -799):**

| Category | Code Range | Description |
|----------|-----------|-------------|
| File I/O | -700 to -719 | DICOM file read/write errors |
| Element | -720 to -739 | Data element parsing errors |
| Encoding | -740 to -759 | VR encoding/decoding errors |
| Network | -760 to -779 | Association and PDU errors |
| Storage | -780 to -799 | Database, cloud, and HSM errors |

**Service-specific error codes (-800 to -899):**

| Category | Code Range | Description |
|----------|-----------|-------------|
| C-STORE | -800 to -819 | Storage service errors |
| C-FIND | -820 to -839 | Query service errors |
| C-MOVE | -840 to -859 | Retrieve service errors |
| Worklist | -860 to -879 | MWL service errors |
| MPPS | -880 to -899 | MPPS service errors |

---

## Security Architecture

### Authentication and Authorization

```
┌─────────────────────────────────────────────────────────────────┐
│                     Security Architecture                        │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                    Transport Security                      │  │
│  │                                                            │  │
│  │  • TLS 1.2/1.3 encryption                                 │  │
│  │  • Certificate validation                                 │  │
│  │  • Mutual authentication (optional)                       │  │
│  │  • Modern cipher suites                                   │  │
│  └───────────────────────────────────────────────────────────┘  │
│                                                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                    Access Control                          │  │
│  │                                                            │  │
│  │  • AE Title whitelist                                     │  │
│  │  • IP-based filtering                                     │  │
│  │  • SOP Class restrictions per AE                          │  │
│  │  • Operation-level permissions                            │  │
│  └───────────────────────────────────────────────────────────┘  │
│                                                                  │
│  ┌───────────────────────────────────────────────────────────┐  │
│  │                    Audit Logging                           │  │
│  │                                                            │  │
│  │  • All DICOM operations logged                            │  │
│  │  • PHI access tracking                                    │  │
│  │  • Tamper-evident log storage                             │  │
│  │  • Compliance: HIPAA, GDPR, IHE ATNA                      │  │
│  └───────────────────────────────────────────────────────────┘  │
└─────────────────────────────────────────────────────────────────┘
```

---

## Build Requirements

### Base Requirements

| Component | Version | Notes |
|-----------|---------|-------|
| CMake | 3.20+ | Build system generator |
| C++ Standard | C++20 | Required for concepts, ranges, std::format |
| GCC | 13+ | Ubuntu 24.04+ provides GCC 13 with std::format (required by logger_system) |
| Clang/Apple Clang | 15+ | macOS 14+ provides Apple Clang 15 |
| MSVC | 2022+ (v17.x) | Visual Studio 2022 |

### CI/CD Test Matrix

| Platform | OS | Compiler |
|----------|-----|----------|
| Linux | Ubuntu 24.04 | GCC 13, Clang 18 |
| macOS | macOS 14 | Apple Clang 15 |
| Windows | Windows 2022 | MSVC 2022 |

---

## C++20 Module Architecture

PACS System defines C++20 module interfaces (`src/modules/`) as an alternative to the header-based interface.
The primary module `kcenon.pacs` re-exports the names that the public headers declare, in the same
`kcenon::pacs::` namespaces.

> **Status**: the [C++20 Modules workflow](../.github/workflows/modules.yml) configures with
> `-DPACS_BUILD_MODULES=ON` on Ubuntu 24.04 with Clang 18 (`clang-scan-deps-18`), Ninja, and
> CMake 3.31 (the runner image's CMake; 18.1.3 and 3.31.6 when this was written, and the job
> prints the versions it uses), builds `pacs_system_modules`, `module_example`, and
> `module_tests`, and runs `module_example` and the module tests. No other compiler builds the
> module target in CI:
> GCC and MSVC module builds are untested, and AppleClang cannot build it (CMake rejects the target
> at configure time because AppleClang has no module dependency scanner). The header-based
> interface remains the primary API.

### Module Structure

`src/modules/pacs.cppm` imports the following partitions:

| Module | Contents |
|--------|----------|
| `kcenon.pacs` | Primary module (imports all partitions; `kcenon::pacs::module_version`) |
| `kcenon.pacs:core` | Tags, elements, datasets, Part 10 files, dictionary, `tags::` constants, events, `Result<T>` helpers |
| `kcenon.pacs:encoding` | VR types, transfer syntaxes, VR codecs, compression codecs, SIMD feature checks |
| `kcenon.pacs:storage` | File, S3, Azure, and HSM storage, index database, records and queries (needs `pacs_storage`) |
| `kcenon.pacs:security` | RBAC, certificates and digital signatures, anonymization |
| `kcenon.pacs:network` | Association, PDU types, PDU encoder/decoder and buffer pool, `dicom_server`, v2 server |
| `kcenon.pacs:network_dimse` | DIMSE messages, command fields, status checks, message factories |
| `kcenon.pacs:services` | SCP/SCU implementations, SOP class registry and UIDs, storage status |
| `kcenon.pacs:services_cache` | Query and LRU caches; cursors, streaming, and parallel queries when `PACS_WITH_DATABASE_SYSTEM` is defined |
| `kcenon.pacs:services_validation` | IOD validators |
| `kcenon.pacs:workflow` | Task scheduler, auto prefetch, study locks (needs `pacs_workflow`) |
| `kcenon.pacs:web` | REST server and DICOMweb helpers (needs `pacs_web`) |
| `kcenon.pacs:integration` | Ecosystem adapters (needs `pacs_integration`) |
| `kcenon.pacs:ai` | AI service connector, result handler, AIRA assessments (needs `pacs_ai`) |
| `kcenon.pacs:monitoring` | Health checks, metrics, collectors (needs `pacs_monitoring`) |
| `kcenon.pacs:di` | Dependency injection utilities |

A partition marked "needs `pacs_<name>`" exports its names only when that library target is
built: `cmake/targets.cmake` then links the library into `pacs_system_modules` and defines
`PACS_MODULES_WITH_<NAME>`; otherwise the partition is empty. Partitions are internal to the
module, so consumers write `import kcenon.pacs;` (a partition such as `kcenon.pacs:core` cannot be
imported from outside the module). Configuring fails if a `.cppm` file under `src/modules/` is
missing from the target.

### Names the Module Does Not Export

- Namespace-scope `constexpr` variables declared without `inline` have internal linkage, and a
  module cannot export them: `kcenon::pacs::error_codes`, the DIMSE `status_*` codes and the
  `tag_*` and `priority_*` command constants, `kcenon::pacs::security::Action`, and the PDU limits
  in `pdu_types.h`. Include the declaring header next to `import kcenon.pacs;` to use them.
- The bare `pacs::` namespace: like the headers, the module declares only `kcenon::pacs::`. Code
  that still uses `pacs::` includes `<kcenon/pacs/compat/namespace_compat.h>`, which also works
  next to the import.

### Module Tier Hierarchy

```
┌─────────────────────────────────────────────────────────────────┐
│                        Tier 6: Optional                          │
│                    (ai, monitoring, di)                          │
├─────────────────────────────────────────────────────────────────┤
│                        Tier 5: Application                       │
│                  (workflow, web, integration)                    │
├─────────────────────────────────────────────────────────────────┤
│                        Tier 4: Services                          │
│      (services, services_cache, services_validation)             │
├─────────────────────────────────────────────────────────────────┤
│                        Tier 3: Protocol                          │
│                  (network, network_dimse)                        │
├─────────────────────────────────────────────────────────────────┤
│                       Tier 2: Infrastructure                     │
│                (encoding, storage, security)                     │
├─────────────────────────────────────────────────────────────────┤
│                        Tier 1: Foundation                        │
│                          (core)                                  │
└─────────────────────────────────────────────────────────────────┘
```

### Usage

**Building with Modules:**
```bash
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++-18 \
  -DPACS_BUILD_MODULES=ON -DPACS_BUILD_EXAMPLES=ON
cmake --build build --target pacs_system_modules module_example
./build/bin/module_example
```

**Using in Application Code:**

`tools/module_example/main.cpp` is the full example that CI builds and runs.

```cpp
import kcenon.pacs;

int main() {
    kcenon::pacs::core::dicom_dataset dataset;
    dataset.set_string(kcenon::pacs::core::tags::patient_name,
                       kcenon::pacs::encoding::vr_type::PN, "DOE^JOHN");
    const auto& syntax = kcenon::pacs::encoding::transfer_syntax::explicit_vr_little_endian;
    return (dataset.size() == 1 && syntax.is_valid()) ? 0 : 1;
}
```

### Requirements (Module-Specific)

> **Note**: These are additional requirements beyond the [base build requirements](#build-requirements) and apply only when building with C++20 modules enabled (`-DPACS_BUILD_MODULES=ON`).

- CMake 3.28 or later, with a generator that supports C++20 modules (Ninja)
- A compiler that CMake supports for modules (Clang 16+, GCC 14+, or MSVC 2022 17.4+); CI builds
  only with Clang 18
- C++20 standard enabled

> **Note**: C++20 modules are experimental. The header-based interface remains the primary API.

---

## Ecosystem Dependencies

pacs_system sits at **Tier 5** in the kcenon ecosystem, the highest-level application.

```mermaid
graph TD
    A[common_system] --> B[thread_system]
    A --> C[container_system]
    B --> D[logger_system]
    B --> E[monitoring_system]
    D --> F[database_system]
    E --> F
    F --> G[network_system]
    G --> H[pacs_system]

    style H fill:#f9f,stroke:#333,stroke-width:3px
```

> **Ecosystem reference**:
> [common_system](https://github.com/kcenon/common_system) — Tier 0: Result&lt;T&gt;, IExecutor
> [container_system](https://github.com/kcenon/container_system) — Tier 1: DICOM data serialization
> [thread_system](https://github.com/kcenon/thread_system) — Tier 1: Concurrency (via network_system)
> [logger_system](https://github.com/kcenon/logger_system) — Tier 2: Logging (via network_system)
> [monitoring_system](https://github.com/kcenon/monitoring_system) — Tier 3: Observability (optional)
> [network_system](https://github.com/kcenon/network_system) — Tier 4: TCP/TLS transport for DICOM
> [database_system](https://github.com/kcenon/database_system) — Tier 3: Database abstraction (optional)

---

## Document History

| Version | Date | Author | Changes |
|---------|------|--------|---------|
| 0.1.0.0 | 2025-11-30 | kcenon | Initial release |
| 0.1.1.0 | 2025-12-04 | kcenon | Updated Thread Model with thread_system migration details |
| 0.1.2.0 | 2025-12-07 | kcenon | Updated version, confirmed Thread Model reflects migration (Epic #153) |
| 0.1.3.0 | 2026-01-06 | kcenon | Added C++20 Module Architecture section (Issue #507) |
| 0.1.4.0 | 2026-02-09 | raphaelshin | Added: Build Requirements section, database_system to ecosystem integration. Clarified: Module-specific vs base build requirements for Issue #674. |

---

*Document Version: 0.1.4.0*
*Created: 2025-11-30*
*Updated: 2026-02-09*
*Author: kcenon@naver.com*
