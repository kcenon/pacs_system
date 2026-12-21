---
doc_id: "PAC-FEAT-002"
doc_title: "PACS System Features"
doc_version: "0.2.0"
doc_date: "2026-04-04"
doc_status: "Released"
project: "pacs_system"
category: "FEAT"
---

# PACS System Features

> **SSOT**: This document is the single source of truth for **PACS System Features**.

> **Version:** 0.2.0.0
> **Last Updated:** 2026-02-09
> **Language:** **English** | [한국어](FEATURES.kr.md)

This document provides comprehensive details on all features available in the PACS system.

> **Phase Definitions**: See [PRD Development Phases](PRD.md#development-phases) for the authoritative phase definitions. Feature sections below correspond to phases as follows:
> - **Phase 1**: DICOM Core Features
> - **Phase 2**: Network Protocol Features, Compression Codecs
> - **Phase 3**: DICOM Services, Storage Backend
> - **Phase 4**: Security, Monitoring, Workflow, Ecosystem Integration (advanced), Error Handling
> - **Phase 5** (Planned): Enterprise Features — Enhanced Metrics (see [Planned Features](#planned-features))
>
> **Release status**: the components listed for Phases 1-4 are in the `v0.1.0` tag. The feature
> descriptions on this page were written before that tag and do not cover later work on the
> default branch (for example the IHE XDS.b actors under `include/kcenon/pacs/ihe/xds/`, the
> `include/kcenon/pacs/` header layout, and the `pacs_system::pacs_system` CMake contract), which is
> unreleased. The code examples use the headers and the `kcenon::pacs::` namespace of the default
> branch, so they do not build against the `v0.1.0` tag, whose headers are under `include/pacs/`.
>
> **Note**: Connection Pooling was originally listed as a Phase 5 feature but is already fully implemented in the Client Module (`remote_node_manager`). See [Remote Node Manager](#remote-node-manager-connection-pooling) for details.

---

## Table of Contents

- [DICOM Core Features](#dicom-core-features)
- [Network Protocol Features](#network-protocol-features)
- [DICOM Services](#dicom-services)
- [Storage Backend](#storage-backend)
- [Ecosystem Integration](#ecosystem-integration)
- [Security Features](#security-features)
- [Monitoring and Observability](#monitoring-and-observability)
- [Workflow Services](#workflow-services)
- [Error Handling](#error-handling)
- [Planned Features](#planned-features)

---

## DICOM Core Features

### Data Element Processing

**Implementation**: Complete DICOM Data Element parser and encoder supporting all 34 Value Representations (VR).

**Features**:
- Parse and encode DICOM Data Elements (Tag, VR, Length, Value)
- Support for all 34 standard VR types (PS3.5, including DICOM 2019b additions)
- Automatic VR determination from Data Dictionary
- Little Endian and Big Endian byte ordering
- Explicit and Implicit VR encoding support

**Classes**:
- `dicom_element` - Core data element representation
- `dicom_tag` - Tag identification (group, element)
- `vr_type` - Value Representation enumeration
- `vr_codec` - VR-specific encoding/decoding

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_element.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>

using namespace kcenon::pacs::core;
using kcenon::pacs::encoding::vr_type;

// Create a Patient Name element
auto patient_name = dicom_element::from_string(
    tags::patient_name,          // (0010,0010)
    vr_type::PN,                 // Person Name
    "Doe^John"                   // Value
);

// Access element properties
auto tag = patient_name.tag();           // (0010,0010)
auto vr = patient_name.vr();             // vr_type::PN
auto value = patient_name.as_string();   // Result<std::string> holding "Doe^John"
```

### Value Representation Types

All 34 DICOM VR types are supported with appropriate container_system mappings:

| Category | VR Types | Description |
|----------|----------|-------------|
| **String** | AE, AS, CS, DA, DS, DT, IS, LO, LT, PN, SH, ST, TM, UC, UI, UR, UT | Text-based values |
| **Numeric** | FL, FD, SL, SS, UL, US | Numeric values |
| **Binary** | OB, OD, OF, OL, OV, OW, UN | Binary data |
| **Special** | AT, SQ, SV, UV | Tags, Sequences, and 64-bit integers |

**VR Features**:
- Automatic padding for fixed-length VRs
- Character set handling (ISO-IR 100, UTF-8)
- Multiplicity support with value delimiter `\`
- Validation of VR constraints (length, format)

### Data Set Operations

**Implementation**: Ordered collection of Data Elements with efficient lookup and manipulation.

**Features**:
- Create, read, update, delete data elements
- Iterate elements in tag order
- Search by tag, keyword, or path expression
- Deep copy and move semantics
- Nested sequence support
- Data set merging with conflict resolution

**Classes**:
- `dicom_dataset` - Main data set container
- `dataset_iterator` - Forward iterator
- `dataset_path` - Path expression for nested access

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>

using namespace kcenon::pacs::core;
using kcenon::pacs::encoding::vr_type;

// Create a data set
dicom_dataset dataset;

// Add elements
dataset.set_string(tags::patient_name, vr_type::PN, "Doe^John");
dataset.set_string(tags::patient_id, vr_type::LO, "12345");
dataset.set_string(tags::study_date, vr_type::DA, "20250130");
dataset.set_numeric<uint16_t>(tags::rows, vr_type::US, 512);
dataset.set_numeric<uint16_t>(tags::columns, vr_type::US, 512);

// Get values
auto name = dataset.get_string(tags::patient_name);
auto rows = dataset.get_numeric<uint16_t>(tags::rows).value_or(0);

// Check existence
if (dataset.contains(tags::pixel_data)) {
    auto pixels = dataset.get(tags::pixel_data)->raw_data();
}

// Iterate all elements (ordered by tag)
for (const auto& [tag, element] : dataset) {
    std::cout << tag.to_string() << ": " << element.as_string().unwrap_or("") << "\n";
}
```

### DICOM File Handling (Part 10)

**Implementation**: Complete DICOM file format support per PS3.10.

**Features**:
- Read DICOM files with 128-byte preamble
- Validate DICM prefix
- Parse File Meta Information (Group 0002)
- Support multiple Transfer Syntaxes
- Write DICOM Part 10 compliant files
- Handle File Meta Information Header

**Classes**:
- `dicom_file` - File reader/writer
- `file_meta_info` - Group 0002 elements
- `transfer_syntax` - Transfer Syntax handling

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_file.h>

using namespace kcenon::pacs::core;
using kcenon::pacs::encoding::transfer_syntax;
using kcenon::pacs::encoding::vr_type;

// Read DICOM file
auto result = dicom_file::open("/path/to/image.dcm");
if (result.is_ok()) {
    auto& file = result.value();
    auto& dataset = file.dataset();
    auto ts = file.transfer_syntax();

    std::cout << "Patient: " << dataset.get_string(tags::patient_name) << "\n";
    std::cout << "Transfer Syntax: " << ts.uid() << "\n";
}

// Write DICOM file (File Meta Information is generated from the dataset)
dicom_dataset dataset;
dataset.set_string(tags::sop_class_uid, vr_type::UI, "1.2.840.10008.5.1.4.1.1.2");
dataset.set_string(tags::sop_instance_uid, vr_type::UI, "1.2.3.4.5");
auto file = dicom_file::create(std::move(dataset), transfer_syntax::explicit_vr_little_endian);

auto write_result = file.save("/path/to/output.dcm");
if (write_result.is_err()) {
    std::cerr << "Write failed: " << write_result.error().message << "\n";
}
```

### Transfer Syntax Support

**Supported Transfer Syntaxes**:

| Transfer Syntax | UID | Status |
|-----------------|-----|--------|
| Implicit VR Little Endian | 1.2.840.10008.1.2 | ✅ Implemented |
| Explicit VR Little Endian | 1.2.840.10008.1.2.1 | ✅ Implemented |
| Explicit VR Big Endian | 1.2.840.10008.1.2.2 | ✅ Implemented |
| JPEG Baseline | 1.2.840.10008.1.2.4.50 | ✅ Implemented |
| JPEG Lossless | 1.2.840.10008.1.2.4.70 | ✅ Implemented |
| JPEG 2000 Lossless | 1.2.840.10008.1.2.4.90 | ✅ Implemented |
| JPEG 2000 | 1.2.840.10008.1.2.4.91 | ✅ Implemented |
| RLE Lossless | 1.2.840.10008.1.2.5 | ✅ Implemented |
| JPEG-LS Lossless | 1.2.840.10008.1.2.4.80 | ✅ Implemented |
| JPEG-LS Near-Lossless | 1.2.840.10008.1.2.4.81 | ✅ Implemented |

### Undefined Length Support

**Implementation**: Full support for undefined length data elements as specified in DICOM PS3.5.

| Feature | Status | Description |
|---------|--------|-------------|
| Undefined Length Sequences (SQ) | ✅ Implemented | Sequences with length 0xFFFFFFFF, terminated by Sequence Delimitation Item |
| Undefined Length Sequence Items | ✅ Implemented | Items with length 0xFFFFFFFF, terminated by Item Delimitation Item |
| Encapsulated Pixel Data | ✅ Implemented | Pixel data with undefined length containing compressed fragments |
| Basic Offset Table | ✅ Implemented | First item in encapsulated pixel data for random access |
| Multi-fragment Frames | ✅ Implemented | Frames spread across multiple fragment items |
| Nested Sequences | ✅ Implemented | Sequences containing sequences at any nesting level |

**Delimiter Tags**:
- Item Tag: `(FFFE,E000)`
- Item Delimitation Item: `(FFFE,E00D)`
- Sequence Delimitation Item: `(FFFE,E0DD)`

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_file.h>

using namespace kcenon::pacs::core;

// Read DICOM file with undefined length sequences
auto result = dicom_file::open("compressed_image.dcm");
if (result.is_ok()) {
    auto& file = result.value();

    // Access sequence with undefined length
    if (file.dataset().has_sequence(tags::referenced_sop_sequence)) {
        const auto* seq = file.dataset().get_sequence(tags::referenced_sop_sequence);
        for (const auto& item : *seq) {
            std::cout << "Referenced SOP Instance UID: "
                      << item.get_string(tags::referenced_sop_instance_uid) << "\n";
        }
    }

    // Access encapsulated pixel data
    if (const auto* pixel_elem = file.dataset().get(tags::pixel_data)) {
        auto raw_data = pixel_elem->raw_data();
        // raw_data contains the encapsulated fragments
    }
}
```

---

## Network Protocol Features

### Upper Layer Protocol (PDU)

**Implementation**: Complete DICOM Upper Layer Protocol per PS3.8.

**PDU Types Supported**:

| PDU Type | Code | Description |
|----------|------|-------------|
| A-ASSOCIATE-RQ | 0x01 | Association Request |
| A-ASSOCIATE-AC | 0x02 | Association Accept |
| A-ASSOCIATE-RJ | 0x03 | Association Reject |
| P-DATA-TF | 0x04 | Data Transfer |
| A-RELEASE-RQ | 0x05 | Release Request |
| A-RELEASE-RP | 0x06 | Release Response |
| A-ABORT | 0x07 | Abort |

**Classes**:
- `pdu_encoder` - PDU serialization
- `pdu_decoder` - PDU deserialization
- `associate_rq_pdu` - A-ASSOCIATE-RQ structure
- `associate_ac_pdu` - A-ASSOCIATE-AC structure
- `p_data_pdu` - P-DATA-TF structure

### Association Management

**Implementation**: Full association state machine with presentation context negotiation.

**Features**:
- 13-state association state machine (PS3.8 Sta1-Sta13)
- Presentation context negotiation
- Abstract Syntax and Transfer Syntax matching
- Maximum PDU size negotiation
- Multiple simultaneous associations
- Association timeout handling
- Extended negotiation support

**Association States**:
```
┌──────────────────────────────────────────────────────────┐
│            Association State Machine (PS3.8 Sta1-Sta13)   │
├──────────────────────────────────────────────────────────┤
│  Sta1  (Idle)                                            │
│  Sta2  (Transport Connection Open - Initiator)           │
│  Sta3  (Awaiting Local A-ASSOCIATE Response)             │
│  Sta4  (Awaiting Transport Connection Open - Acceptor)   │
│  Sta5  (Awaiting A-ASSOCIATE-AC/RJ)                      │
│  Sta6  (Association Established)                         │
│  Sta7  (Awaiting A-RELEASE-RP)                           │
│  Sta8  (Awaiting A-RELEASE-RP - Release Collision)       │
│  Sta9  (Release Collision Requestor Side)                │
│  Sta10 (Release Collision Acceptor Side)                  │
│  Sta11 (Release Collision Requestor - Awaiting RP)       │
│  Sta12 (Release Collision Acceptor - Awaiting RP)        │
│  Sta13 (Awaiting Transport Connection Close - Error)     │
│                                                          │
│  Primary flow: Sta1 → Sta4 → Sta5 → Sta6 → Sta7 → Sta1 │
└──────────────────────────────────────────────────────────┘
```

**Example**:
```cpp
#include <kcenon/pacs/network/association.h>
#include <kcenon/pacs/services/sop_classes/ct_storage.h>

using namespace kcenon::pacs::network;
using kcenon::pacs::services::sop_classes::ct_image_storage_uid;

// Configure association
association_config config;
config.calling_ae_title = "MY_SCU";
config.called_ae_title = "PACS_SCP";
config.max_pdu_length = 16384;

// Add presentation contexts (context IDs are odd numbers)
config.proposed_contexts.push_back({
    1,
    std::string(ct_image_storage_uid),
    {"1.2.840.10008.1.2.1"}  // Explicit VR Little Endian
});

// Create association
auto result = association::connect("192.168.1.100", 11112, config);
if (result.is_ok()) {
    auto& assoc = result.value();

    // Perform DIMSE operations...

    auto release_result = assoc.release();  // Graceful release
}
```

### DIMSE Message Exchange

**Implementation**: Complete DIMSE-C and DIMSE-N message support.

**DIMSE-C Services**:

| Service | Status | Description |
|---------|--------|-------------|
| C-ECHO | ✅ Implemented | Verification |
| C-STORE | ✅ Implemented | Storage |
| C-FIND | ✅ Implemented | Query |
| C-MOVE | ✅ Implemented | Retrieve (Move) |
| C-GET | ✅ Implemented | Retrieve (Get) |

**DIMSE-N Services**:

| Service | Status | Description |
|---------|--------|-------------|
| N-CREATE | ✅ Implemented | Create managed SOP instance (MPPS, Print) |
| N-SET | ✅ Implemented | Modify object attributes (MPPS) |
| N-GET | ✅ Implemented | Get attribute values with selective retrieval |
| N-EVENT-REPORT | ✅ Implemented | Event notification (Storage Commitment) |
| N-ACTION | ✅ Implemented | Action request (Storage Commitment) |
| N-DELETE | ✅ Implemented | Delete managed SOP instance (Print) |

---

## DICOM Services

### Verification Service (C-ECHO)

**Implementation**: DICOM Verification SOP Class for connectivity testing.

**Features**:
- Verification SCP (responder)
- Verification SCU (initiator)
- Connection health checking
- Association validation

**SOP Class**: Verification SOP Class (1.2.840.10008.1.1)

The SCP side is `verification_scp`, registered on a `dicom_server`. There is no separate
verification SCU class: an SCU sends C-ECHO-RQ over an `association`, as `tools/echo_scu` does.

**Example**:
```cpp
#include <kcenon/pacs/network/association.h>
#include <kcenon/pacs/network/dimse/dimse_message.h>
#include <kcenon/pacs/services/verification_scp.h>

using namespace kcenon::pacs::network;
using kcenon::pacs::services::verification_sop_class_uid;

// Propose the Verification SOP Class
association_config config;
config.calling_ae_title = "MY_SCU";
config.called_ae_title = "PACS_SCP";
config.proposed_contexts.push_back({
    1, std::string(verification_sop_class_uid), {"1.2.840.10008.1.2.1"}});

// Test connectivity
auto result = association::connect("192.168.1.100", 11112, config);
if (result.is_ok()) {
    auto& assoc = result.value();
    if (auto context_id = assoc.accepted_context_id(verification_sop_class_uid)) {
        auto sent = assoc.send_dimse(*context_id, dimse::make_c_echo_rq(1));
        auto response = assoc.receive_dimse();
        if (sent.is_ok() && response.is_ok() &&
            response.value().second.status() == dimse::status_success) {
            std::cout << "DICOM Echo successful!\n";
        }
    }
    auto release_result = assoc.release();
} else {
    std::cerr << "Echo failed: " << result.error().message << "\n";
}
```

### Storage Service (C-STORE)

**Implementation**: Storage SCP/SCU for receiving and sending DICOM images.

**Features**:
- Receive images from modalities (SCP)
- Send images to PACS/viewers (SCU)
- Multiple storage SOP classes
- Concurrent image reception
- Duplicate detection
- Storage commitment (N-ACTION/N-EVENT-REPORT)

**Supported SOP Classes**:

| SOP Class | UID | Status |
|-----------|-----|--------|
| CT Image Storage | 1.2.840.10008.5.1.4.1.1.2 | ✅ |
| MR Image Storage | 1.2.840.10008.5.1.4.1.1.4 | ✅ |
| CR Image Storage | 1.2.840.10008.5.1.4.1.1.1 | ✅ |
| DX Image Storage | 1.2.840.10008.5.1.4.1.1.1.1 | ✅ |
| Secondary Capture | 1.2.840.10008.5.1.4.1.1.7 | ✅ |
| US Image Storage | 1.2.840.10008.5.1.4.1.1.6.1 | ✅ |
| US Multi-frame Image Storage | 1.2.840.10008.5.1.4.1.1.3.1 | ✅ |
| XA Image Storage | 1.2.840.10008.5.1.4.1.1.12.1 | ✅ |
| Enhanced XA Image Storage | 1.2.840.10008.5.1.4.1.1.12.1.1 | ✅ |
| XRF Image Storage | 1.2.840.10008.5.1.4.1.1.12.2 | ✅ |
| X-Ray 3D Angiographic Image Storage | 1.2.840.10008.5.1.4.1.1.13.1.1 | ✅ |
| X-Ray 3D Craniofacial Image Storage | 1.2.840.10008.5.1.4.1.1.13.1.2 | ✅ |
| NM Image Storage | 1.2.840.10008.5.1.4.1.1.20 | ✅ |
| NM Image Storage (Retired) | 1.2.840.10008.5.1.4.1.1.5 | ✅ |
| PET Image Storage | 1.2.840.10008.5.1.4.1.1.128 | ✅ |
| Enhanced PET Image Storage | 1.2.840.10008.5.1.4.1.1.130 | ✅ |
| Legacy Converted Enhanced PET Image Storage | 1.2.840.10008.5.1.4.1.1.128.1 | ✅ |
| RT Plan Storage | 1.2.840.10008.5.1.4.1.1.481.5 | ✅ |
| RT Dose Storage | 1.2.840.10008.5.1.4.1.1.481.2 | ✅ |
| RT Structure Set Storage | 1.2.840.10008.5.1.4.1.1.481.3 | ✅ |
| RT Image Storage | 1.2.840.10008.5.1.4.1.1.481.1 | ✅ |
| RT Beams Treatment Record Storage | 1.2.840.10008.5.1.4.1.1.481.4 | ✅ |
| RT Brachy Treatment Record Storage | 1.2.840.10008.5.1.4.1.1.481.6 | ✅ |
| RT Treatment Summary Record Storage | 1.2.840.10008.5.1.4.1.1.481.7 | ✅ |
| RT Ion Plan Storage | 1.2.840.10008.5.1.4.1.1.481.8 | ✅ |
| RT Ion Beams Treatment Record Storage | 1.2.840.10008.5.1.4.1.1.481.9 | ✅ |
| Segmentation Storage | 1.2.840.10008.5.1.4.1.1.66.4 | ✅ |
| Surface Segmentation Storage | 1.2.840.10008.5.1.4.1.1.66.5 | ✅ |
| Basic Text SR Storage | 1.2.840.10008.5.1.4.1.1.88.11 | ✅ |
| Enhanced SR Storage | 1.2.840.10008.5.1.4.1.1.88.22 | ✅ |
| Comprehensive SR Storage | 1.2.840.10008.5.1.4.1.1.88.33 | ✅ |
| Comprehensive 3D SR Storage | 1.2.840.10008.5.1.4.1.1.88.34 | ✅ |
| Extensible SR Storage | 1.2.840.10008.5.1.4.1.1.88.35 | ✅ |
| Key Object Selection Document Storage | 1.2.840.10008.5.1.4.1.1.88.59 | ✅ |
| Mammography CAD SR Storage | 1.2.840.10008.5.1.4.1.1.88.50 | ✅ |
| Chest CAD SR Storage | 1.2.840.10008.5.1.4.1.1.88.65 | ✅ |
| Colon CAD SR Storage | 1.2.840.10008.5.1.4.1.1.88.69 | ✅ |
| X-Ray Radiation Dose SR Storage | 1.2.840.10008.5.1.4.1.1.88.67 | ✅ |

**Example**:
```cpp
#include <kcenon/pacs/network/dicom_server.h>
#include <kcenon/pacs/services/storage_scp.h>
#include <kcenon/pacs/storage/file_storage.h>

using namespace kcenon::pacs::network;
using namespace kcenon::pacs::services;
namespace core = kcenon::pacs::core;
namespace storage = kcenon::pacs::storage;

// Configure the server (AE title, port, association limit)
server_config config;
config.ae_title = "PACS_SCP";
config.port = 11112;
config.max_associations = 10;

// Files go to /data/dicom through file_storage
storage::file_storage_config storage_config;
storage_config.root_path = "/data/dicom";
storage::file_storage file_store{storage_config};

// Configure Storage SCP
auto storage_service = std::make_shared<storage_scp>(storage_scp_config{});
storage_service->set_handler(
    [&file_store](const core::dicom_dataset& dataset, const std::string& calling_ae,
                  const std::string& sop_class_uid, const std::string& sop_instance_uid) {
        std::cout << "Received: " << sop_instance_uid << "\n";
        return file_store.store(dataset).is_ok() ? storage_status::success
                                                 : storage_status::out_of_resources;
    });

// Start server
dicom_server server{config};
server.register_service(storage_service);

auto result = server.start();
if (result.is_ok()) {
    server.wait_for_shutdown();
}
```

### Query/Retrieve Service (C-FIND, C-MOVE)

**Implementation**: Query and retrieve images based on Patient/Study/Series/Image hierarchy.

**Query Levels**:

| Level | Key Attributes | Optional Attributes |
|-------|---------------|---------------------|
| Patient | PatientID | PatientName, PatientBirthDate |
| Study | StudyInstanceUID | StudyDate, Modality, AccessionNumber |
| Series | SeriesInstanceUID | SeriesNumber, SeriesDescription |
| Image | SOPInstanceUID | InstanceNumber |

**Information Models**:
- Patient Root Query/Retrieve Information Model
- Study Root Query/Retrieve Information Model

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/services/query_scu.h>

using namespace kcenon::pacs::network;
using namespace kcenon::pacs::services;
using kcenon::pacs::encoding::vr_type;
namespace tags = kcenon::pacs::core::tags;

// Open an association that proposes Study Root C-FIND
association_config config;
config.calling_ae_title = "MY_SCU";
config.called_ae_title = "PACS_SCP";
config.proposed_contexts.push_back({
    1, std::string(study_root_find_sop_class_uid), {"1.2.840.10008.1.2.1"}});

auto assoc_result = association::connect("192.168.1.100", 11112, config);
if (assoc_result.is_ok()) {
    auto& assoc = assoc_result.value();

    // Build query
    kcenon::pacs::core::dicom_dataset query;
    query.set_string(tags::query_retrieve_level, vr_type::CS, "STUDY");
    query.set_string(tags::patient_name, vr_type::PN, "Doe*");
    query.set_string(tags::study_date, vr_type::DA, "20250101-20250130");
    query.set_string(tags::study_instance_uid, vr_type::UI, "");

    // Execute query
    query_scu scu;
    auto result = scu.find(assoc, query);
    if (result.is_ok()) {
        for (const auto& study : result.value().matches) {
            std::cout << "Study: " << study.get_string(tags::study_instance_uid) << "\n";
        }
    }

    auto release_result = assoc.release();
}
```

### Modality Worklist Service

**Implementation**: Query scheduled procedures from RIS/HIS systems.

**Features**:
- Scheduled Procedure Step information
- Patient demographics
- Scheduled station AE Title filtering
- Date range queries

**SOP Class**: Modality Worklist Information Model (1.2.840.10008.5.1.4.31)

### MPPS Service

**Implementation**: Track procedure execution status.

**Features**:
- Create MPPS instance (N-CREATE)
- Update procedure status (N-SET)
- Track IN PROGRESS, COMPLETED, DISCONTINUED states
- Link performed series to scheduled procedures

**SOP Class**: Modality Performed Procedure Step (1.2.840.10008.3.1.2.3.3)

### Storage Commitment Push Model Service

**Implementation**: Storage Commitment Push Model SCP/SCU per DICOM PS3.4 Annex J.

**Features**:
- N-ACTION request handling for commitment requests
- Instance existence verification against storage backend
- N-EVENT-REPORT with per-instance success/failure status
- Transaction UID tracking for commitment lifecycle
- Persistent commitment records via `commitment_repository` (V8 database migration)
- Statistics tracking (actions processed, instances committed/failed)

**Protocol Flow**:
```
SCU (Modality)                      SCP (PACS)
 |                                   |
 |-- N-ACTION-RQ ------------------>|
 |   Transaction UID                 |
 |   Referenced SOP Sequence         |
 |<-- N-ACTION-RSP (Success) -------|
 |                                   |
 |   ... SCP verifies storage ...    |
 |                                   |
 |<-- N-EVENT-REPORT-RQ ------------|
 |   Transaction UID                 |
 |   Success/Failed Sequences        |
 |-- N-EVENT-REPORT-RSP ----------->|
```

**SOP Class**: Storage Commitment Push Model (1.2.840.10008.1.20.1)

**Classes**:
- `storage_commitment_scp` - SCP service handling N-ACTION requests
- `storage_commitment_scu` - SCU client for sending commitment requests
- `storage_commitment_types` - Data types (SOP references, failure reasons, transaction records)
- `commitment_repository` - Database persistence for commitment tracking

### Character Set Support

**Implementation**: DICOM character set encoding/decoding per PS3.5 Section 6.1.

**Features**:
- DICOM Character Set Registry with all standard character sets
- ISO 2022 escape sequence parser for multi-byte character sets
- CJK (Chinese, Japanese, Korean) character set decoding
- ISO-2022-JP stateful encoding/decoding via iconv
- UTF-8 encoding support
- Automatic character set detection from Specific Character Set (0008,0005)
- Integration with dataset for transparent character set handling

**Supported Character Sets**:

| Character Set | ISO Registration | Description |
|--------------|-----------------|-------------|
| ISO-IR 100 | ISO 8859-1 | Latin Alphabet No. 1 |
| ISO-IR 101 | ISO 8859-2 | Latin Alphabet No. 2 |
| ISO-IR 109 | ISO 8859-3 | Latin Alphabet No. 3 |
| ISO-IR 110 | ISO 8859-4 | Latin Alphabet No. 4 |
| ISO-IR 144 | ISO 8859-5 | Cyrillic |
| ISO-IR 127 | ISO 8859-6 | Arabic |
| ISO-IR 126 | ISO 8859-7 | Greek |
| ISO-IR 138 | ISO 8859-8 | Hebrew |
| ISO-IR 148 | ISO 8859-9 | Latin Alphabet No. 5 |
| ISO-IR 13 | JIS X 0201 | Japanese Katakana |
| ISO-IR 166 | TIS 620-2533 | Thai |
| ISO 2022 IR 87 | JIS X 0208 | Japanese Kanji |
| ISO 2022 IR 149 | KS X 1001 | Korean |
| ISO 2022 IR 58 | GB 2312 | Chinese Simplified |
| ISO_IR 192 | UTF-8 | Unicode |
| GB18030 | GB 18030 | Chinese (full) |
| GBK | GBK | Chinese Extended |

---

## Storage Backend

### File System Storage

**Implementation**: Hierarchical file storage with configurable naming.

**Features**:
- Configurable directory structure
- Patient/Study/Series/Image hierarchy
- Atomic file operations
- Duplicate detection
- File locking for concurrent access

**Directory Structure Options**:
```
# Option 1: UID-based (default)
/storage/
  └── {StudyInstanceUID}/
      └── {SeriesInstanceUID}/
          └── {SOPInstanceUID}.dcm

# Option 2: Date-based
/storage/
  └── {YYYY}/
      └── {MM}/
          └── {DD}/
              └── {SOPInstanceUID}.dcm
```

### Index Database

**Implementation**: SQLite-based index for fast queries.

**Schema**:
```sql
-- Patient table
CREATE TABLE patient (
    patient_id TEXT PRIMARY KEY,
    patient_name TEXT,
    patient_birth_date TEXT,
    patient_sex TEXT
);

-- Study table
CREATE TABLE study (
    study_instance_uid TEXT PRIMARY KEY,
    patient_id TEXT REFERENCES patient(patient_id),
    study_date TEXT,
    study_time TEXT,
    accession_number TEXT,
    study_description TEXT,
    modalities_in_study TEXT,
    num_series INTEGER DEFAULT 0,
    num_instances INTEGER DEFAULT 0
);

-- Series table
CREATE TABLE series (
    series_instance_uid TEXT PRIMARY KEY,
    study_instance_uid TEXT REFERENCES study(study_instance_uid),
    series_number INTEGER,
    modality TEXT,
    series_description TEXT,
    num_instances INTEGER DEFAULT 0
);

-- Instance table
CREATE TABLE instance (
    sop_instance_uid TEXT PRIMARY KEY,
    series_instance_uid TEXT REFERENCES series(series_instance_uid),
    sop_class_uid TEXT,
    instance_number INTEGER,
    file_path TEXT,
    file_size INTEGER,
    transfer_syntax TEXT
);
```

### S3 Cloud Storage

**Implementation**: S3-compatible cloud storage backend with dual-implementation architecture — mock client (default) and full AWS SDK client (enabled via `PACS_WITH_AWS_SDK` CMake flag).

**Features**:
- AWS S3 and S3-compatible storage (MinIO, etc.)
- Hierarchical object key structure (Study/Series/SOP)
- Multipart upload support for large files
- Progress callbacks for upload/download monitoring
- Thread-safe operations with shared_mutex
- Configurable connection and timeout settings

**Configuration**:
```cpp
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/storage/s3_storage.h>

using namespace kcenon::pacs::storage;
namespace core = kcenon::pacs::core;

cloud_storage_config config;
config.bucket_name = "my-dicom-bucket";
config.region = "us-east-1";
config.access_key_id = "<access-key-id>";          // Load from your secret store
config.secret_access_key = "<secret-access-key>";  // Never commit real keys

// For MinIO local testing
config.endpoint_url = "http://localhost:9000";

// Multipart upload settings
config.multipart_threshold = 100 * 1024 * 1024;  // 100MB
config.part_size = 10 * 1024 * 1024;  // 10MB
```

**Usage Example**:
```cpp
s3_storage storage{config};

// Store DICOM dataset
core::dicom_dataset ds;
// ... populate dataset with UIDs ...

auto store_result = storage.store(ds);
if (store_result.is_ok()) {
    std::cout << "Stored successfully\n";
}

// Retrieve by SOP Instance UID
auto retrieve_result = storage.retrieve("1.2.3.4.5.6.7.8.9");
if (retrieve_result.is_ok()) {
    auto& dataset = retrieve_result.value();
    std::cout << "Patient: " << dataset.get_string(core::tags::patient_name) << "\n";
}

// Store with progress tracking
auto progress = [](std::size_t transferred, std::size_t total) -> bool {
    std::cout << "Progress: " << (100 * transferred / total) << "%\n";
    return true;  // Continue upload
};
auto progress_result = storage.store_with_progress(ds, progress);
```

**Object Key Structure**:
```
{bucket}/
  └── {StudyInstanceUID}/
      └── {SeriesInstanceUID}/
          └── {SOPInstanceUID}.dcm
```

**Build Configuration**:
- Default (no flags): Uses `mock_s3_client` — in-memory mock for testing without cloud credentials
- `PACS_WITH_AWS_SDK` defined: Uses `aws_s3_client` — full AWS SDK with `PutObject`, `GetObject`, `DeleteObject`, `HeadObject`, `ListObjectsV2`, multipart upload (`CreateMultipartUpload`/`UploadPart`/`CompleteMultipartUpload`), path-style addressing for MinIO

### Azure Blob Storage

**Implementation**: Azure Blob storage backend with dual-implementation architecture — mock client (default) and full Azure SDK client (enabled via `PACS_WITH_AZURE_SDK` CMake flag).

**Features**:
- Azure Blob Storage container support
- Block blob upload for large files (parallel block staging)
- Access tier management (Hot, Cool, Archive)
- Progress callbacks for upload/download monitoring
- Thread-safe operations with shared_mutex
- Azurite emulator support for local testing
- Configurable connection and timeout settings

**Configuration**:
```cpp
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/storage/azure_blob_storage.h>

using namespace kcenon::pacs::storage;
namespace core = kcenon::pacs::core;

azure_storage_config config;
config.container_name = "dicom-container";
config.connection_string = "DefaultEndpointsProtocol=https;AccountName=...";

// For Azurite local testing
config.endpoint_url = "http://127.0.0.1:10000/devstoreaccount1";

// Block blob upload settings
config.block_upload_threshold = 100 * 1024 * 1024;  // 100MB
config.block_size = 4 * 1024 * 1024;  // 4MB

// Access tier
config.access_tier = "Hot";  // Hot, Cool, or Archive
```

**Usage Example**:
```cpp
azure_blob_storage storage{config};

// Store DICOM dataset
core::dicom_dataset ds;
// ... populate dataset with UIDs ...

auto store_result = storage.store(ds);
if (store_result.is_ok()) {
    std::cout << "Stored successfully\n";
}

// Retrieve by SOP Instance UID
auto retrieve_result = storage.retrieve("1.2.3.4.5.6.7.8.9");
if (retrieve_result.is_ok()) {
    auto& dataset = retrieve_result.value();
    std::cout << "Patient: " << dataset.get_string(core::tags::patient_name) << "\n";
}

// Change access tier for archival
auto tier_result = storage.set_access_tier("1.2.3.4.5.6.7.8.9", "Archive");

// Store with progress tracking
auto progress = [](std::size_t transferred, std::size_t total) -> bool {
    std::cout << "Progress: " << (100 * transferred / total) << "%\n";
    return true;  // Continue upload
};
auto progress_result = storage.store_with_progress(ds, progress);
```

**Blob Naming Structure**:
```
{container}/
  └── {StudyInstanceUID}/
      └── {SeriesInstanceUID}/
          └── {SOPInstanceUID}.dcm
```

**Build Configuration**:
- Default (no flags): Uses `mock_azure_client` — in-memory mock for testing without cloud credentials
- `PACS_WITH_AZURE_SDK` defined: Uses `azure_sdk_client` — full Azure SDK with `Upload`, `Download`, `Delete`, `GetProperties`, `ListBlobs`, block blob upload (`StageBlock`/`CommitBlockList`), `SetAccessTier` (Hot/Cool/Archive)

### Hierarchical Storage Management (HSM)

**Implementation**: Three-tier storage system with automatic age-based data migration between tiers.

**Features**:
- Three storage tiers: Hot (fast access), Warm (medium), Cold (archival)
- Automatic background migration based on configurable age policies
- Transparent data retrieval across all tiers
- Statistics tracking and monitoring
- Thread-safe operations with shared_mutex
- Progress and error callbacks for migration operations
- Integration with thread_system for parallel migrations

**Tier Characteristics**:

| Tier | Use Case | Typical Backend | Access Pattern |
|------|----------|-----------------|----------------|
| Hot | Active studies | Local SSD, File System | Frequent read/write |
| Warm | Recent archives | Network storage, S3 | Occasional access |
| Cold | Long-term archive | Azure Archive, Glacier | Rare access |

**Configuration**:
```cpp
#include <kcenon/pacs/storage/azure_blob_storage.h>
#include <kcenon/pacs/storage/file_storage.h>
#include <kcenon/pacs/storage/hsm_storage.h>
#include <kcenon/pacs/storage/s3_storage.h>

using namespace kcenon::pacs::storage;
namespace core = kcenon::pacs::core;

// Configure the age thresholds for automatic migration
hsm_storage_config config;
config.policy.hot_to_warm = std::chrono::days{30};    // Hot to warm after 30 days
config.policy.warm_to_cold = std::chrono::days{180};  // Warm to cold after 180 days
config.policy.auto_migrate = true;

// Configure the tier backends (warm and cold may also be nullptr)
file_storage_config hot_config;
hot_config.root_path = "/data/dicom/hot";

cloud_storage_config warm_config;
warm_config.bucket_name = "dicom-warm";

azure_storage_config cold_config;
cold_config.container_name = "dicom-archive";
cold_config.access_tier = "Archive";

// Create HSM storage with backends
hsm_storage storage{
    std::make_unique<file_storage>(hot_config),
    std::make_unique<s3_storage>(warm_config),
    std::make_unique<azure_blob_storage>(cold_config),
    config
};
```

**Usage Example**:
```cpp
// Store always goes to hot tier
core::dicom_dataset ds;
// ... populate dataset ...
auto store_result = storage.store(ds);

// Retrieve transparently searches all tiers
auto retrieve_result = storage.retrieve("1.2.3.4.5.6.7.8.9");
if (retrieve_result.is_ok()) {
    auto& dataset = retrieve_result.value();
    std::cout << "Patient: " << dataset.get_string(core::tags::patient_name) << "\n";
}

// Check which tier contains the instance
if (auto tier = storage.get_tier("1.2.3.4.5.6.7.8.9")) {
    std::cout << "Stored in: " << to_string(*tier) << "\n";
}

// Manual migration to specific tier
auto migrate_result = storage.migrate("1.2.3.4.5.6.7.8.9", storage_tier::cold);

// Get storage statistics
auto stats = storage.get_hsm_statistics();
std::cout << "Hot tier: " << stats.hot.instance_count << " instances\n";
std::cout << "Warm tier: " << stats.warm.instance_count << " instances\n";
std::cout << "Cold tier: " << stats.cold.instance_count << " instances\n";
```

**Background Migration Service**:
```cpp
#include <kcenon/pacs/storage/hsm_migration_service.h>

// Configure migration service
migration_service_config config;
config.migration_interval = std::chrono::hours{1};  // Run every hour
config.max_concurrent_migrations = 4;

config.on_cycle_complete = [](const migration_result& r) {
    std::cout << "Migrated " << r.instances_migrated << " instances\n";
    std::cout << "Bytes transferred: " << r.bytes_migrated << "\n";
};

config.on_migration_error = [](const std::string& uid, const std::string& err) {
    std::cerr << "Migration failed for " << uid << ": " << err << "\n";
};

// Create and start migration service
hsm_migration_service service{storage, config};
service.start();

// Monitor progress
if (auto time_left = service.time_until_next_cycle()) {
    std::cout << "Next cycle in: " << time_left->count() << " seconds\n";
}

// Trigger immediate migration
service.trigger_cycle();

// Get statistics
auto stats = service.get_cumulative_stats();
std::cout << "Total migrated: " << stats.instances_migrated << "\n";

// Graceful shutdown
service.stop();
```

**Migration Result Structure** (from `include/kcenon/pacs/storage/hsm_types.h`):
```cpp
struct migration_result {
    std::size_t instances_migrated{0};      // Successfully migrated
    std::size_t bytes_migrated{0};          // Total bytes transferred
    std::chrono::milliseconds duration{0};  // Time taken
    std::vector<std::string> failed_uids;   // Failed migrations
    std::size_t instances_skipped{0};       // Not yet eligible

    [[nodiscard]] auto is_success() const noexcept -> bool;         // No failures
    [[nodiscard]] auto total_processed() const noexcept -> std::size_t;
};
```

---

## Ecosystem Integration

### SIMD Optimization

**Implementation**: Platform-specific SIMD acceleration for performance-critical operations.

**Features**:
- Automatic CPU feature detection (SSE2/SSSE3/AVX2/AVX-512 on x86, NEON on ARM)
- Runtime dispatch to optimal SIMD path
- Fallback to scalar implementation when SIMD unavailable
- Zero-copy byte swapping for endianness conversion

**Optimized Operations**:

| Operation | SIMD Support |
|-----------|--------------|
| Byte swap (16-bit) | AVX2, SSSE3, NEON |
| Byte swap (32-bit) | AVX2, SSSE3, NEON |
| Byte swap (64-bit) | AVX2, SSSE3, NEON |

No SIMD speedup measurement is recorded in the repository. The 8-16x range that this table used
to list was the expected speedup stated when SIMD byte swapping was added, not a measured result.
`benchmarks/simd_performance/` contains the byte swap benchmark; see
[Benchmarks](BENCHMARKS.md#simd-benchmarks).

**Usage**:
```cpp
#include <kcenon/pacs/encoding/byte_swap.h>
#include <kcenon/pacs/encoding/simd/simd_config.h>

using namespace kcenon::pacs::encoding;

std::vector<uint8_t> pixel_data(512 * 512 * 2);  // 16-bit OW pixel data

// Automatic SIMD dispatch for bulk byte swapping
auto swapped = swap_ow_bytes(pixel_data);  // Uses best available SIMD

// Check available SIMD features
auto features = simd::get_features();
if (simd::has_avx2()) {
    std::cout << "AVX2 available: 32-byte vector operations\n";
}

// Get optimal vector width for current CPU
size_t width = simd::optimal_vector_width();  // 16, 32, or 64 bytes
```

**Headers** (under `include/kcenon/pacs/encoding/simd/`):
- `simd_config.h` - CPU feature detection
- `simd_types.h` - Portable SIMD type wrappers
- `simd_utils.h` - SIMD utility functions

### container_system Integration

**Purpose**: DICOM data serialization and type-safe value handling.

**Integration Points**:
- VR types mapped to container value types
- Binary serialization for DICOM encoding
- Nested containers for SQ (Sequence) elements
- SIMD acceleration for large arrays

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/integration/container_adapter.h>

using kcenon::pacs::integration::container_adapter;
namespace core = kcenon::pacs::core;

core::dicom_dataset dataset;
dataset.set_string(core::tags::patient_id, kcenon::pacs::encoding::vr_type::LO, "12345");

// Convert DICOM dataset to container
auto container = container_adapter::serialize_dataset(dataset);

// Serialize to binary
auto binary = container_adapter::to_binary(dataset);

// Convert back
auto restored_dataset = container_adapter::deserialize_dataset(*container);
auto restored_from_binary = container_adapter::from_binary(binary);
```

### network_system Integration

**Purpose**: TCP/TLS transport for DICOM communication.

**Integration Points**:
- `messaging_server` → DICOM SCP
- `messaging_client` → DICOM SCU
- `messaging_session` → DICOM Association
- TLS support for secure DICOM

### thread_system Integration

**Purpose**: Concurrent processing of DICOM operations.

**Status:** ✅ **Fully Migrated (in `v0.1.0`)** - See [archive/MIGRATION_COMPLETE.md](archive/MIGRATION_COMPLETE.md)

**Integration Points**:
- `accept_worker` (inherits from `thread_base`) for accept loop with jthread support
- `thread_adapter` pool for association worker management with load balancing
- `cancellation_token` for cooperative graceful shutdown
- Unified thread statistics and monitoring

**Migration Benefits (Epic #153):**

| Metric | Before | After | Improvement |
|--------|--------|-------|-------------|
| Thread management | Manual lifecycle | Automatic jthread | Zero leaks |
| Monitoring | None | Unified statistics | Full visibility |
| Cancellation | Not supported | cancellation_token | Cooperative |

Shutdown time was not measured before the migration, so no before/after ratio exists. After the
migration, [Performance Results](archive/PERFORMANCE_RESULTS.md#4-shutdown-time) records 107 ms with 5 active
connections (pass threshold `< 5000 ms`) and 110 ms under load with 3 workers (pass threshold
`< 10000 ms`).

**Example:**
```cpp
#include <kcenon/pacs/network/dicom_server.h>
#include <kcenon/pacs/services/verification_scp.h>

using namespace kcenon::pacs::network;
using kcenon::pacs::services::verification_scp;

server_config config;
config.ae_title = "PACS_SCP";
config.port = 11112;

// Server uses thread_system internally
dicom_server server{config};
server.register_service(std::make_shared<verification_scp>());
auto start_result = server.start();

// Graceful shutdown with timeout (uses cancellation_token)
server.stop(std::chrono::seconds{5});
```

### network_system V2 Integration (Optional)

**Purpose**: Alternative DICOM server using `messaging_server` for TCP management.

**Status:** ✅ **Available (Optional)**

**Compile Flag:** `PACS_WITH_NETWORK_SYSTEM`

**Components:**
- `dicom_server_v2` - Uses `messaging_server` for connection management
- `dicom_association_handler` - Per-session PDU framing and dispatching

**Example:**
```cpp
#include <kcenon/pacs/network/v2/dicom_server_v2.h>
#include <kcenon/pacs/services/verification_scp.h>

using namespace kcenon::pacs::network;
using kcenon::pacs::services::verification_scp;

server_config config;
config.ae_title = "PACS_SCP";
config.port = 11112;

// Same API, different implementation
v2::dicom_server_v2 server{config};
server.register_service(std::make_shared<verification_scp>());
auto start_result = server.start();
```

### logger_system Integration

**Purpose**: Comprehensive logging and audit trail.

**Log Categories**:
- Association events
- DIMSE operations
- Storage operations
- Error conditions
- Security events (audit)

**ILogger Interface (Issue #309)**:

All DICOM services support injectable logging via `ILogger` interface:

| Component | Logger Support |
|-----------|---------------|
| All SCP services | Constructor/setter injection |
| storage_scu | Constructor injection |
| scp_service base | Protected logger member |

**Benefits**:
- Testable services with mock loggers
- Silent default behavior (NullLogger)
- Runtime logger switching
- DI container integration

**Example**:
```cpp
#include <kcenon/pacs/di/service_registration.h>
#include <kcenon/pacs/services/storage_scp.h>
#include <kcenon/pacs/services/verification_scp.h>

using namespace kcenon::pacs::services;
namespace di = kcenon::pacs::di;

// Default: silent (NullLogger)
verification_scp scp;

// With logging via LoggerService
auto logger = std::make_shared<di::LoggerService>();
verification_scp scp_with_logging(logger);

// Via DI container
auto container = di::create_container();
auto di_logger = container->resolve<di::ILogger>().value();
storage_scp scp_via_di(di_logger);
```

### monitoring_system Integration

**Purpose**: Performance metrics and health monitoring.

**Metrics**:
- Active associations count
- Images stored per minute
- Query response latency
- Storage throughput (MB/s)
- Error rates

---

## Security Features

### TLS Support

**Implementation**: Secure DICOM communication per PS3.15.

**Features**:
- TLS 1.2 and TLS 1.3
- Modern cipher suites
- Certificate validation
- Mutual authentication (optional)

### Access Control (RBAC)

**Documentation**: [SECURITY.md](SECURITY.md)

**Features**:
- **Role-Based Access Control**: Pre-defined roles (Viewer, Technologist, Radiologist, Administrator).
- **Granular Permissions**: Resource-level control (Study, Metadata, System, Audit).
- **User Management**: Creating users and assigning roles via API.
- **API Enforcement**: Secure REST API endpoints with permission checks.
- **AE Title Security**: Association whitelisting (existing).

### Audit Logging

**Features**:
- All DICOM operations logged
- PHI access tracking
- HIPAA-compliant audit trail
- Tamper-evident logging

---

## Monitoring and Observability

### Health Checks

**Endpoints**:
- `/health` - Basic health status
- `/ready` - Readiness probe
- `/live` - Liveness probe

### Metrics

**Prometheus-compatible metrics**:
```
# Association metrics
pacs_associations_active{ae_title="PACS_SCP"}
pacs_associations_total{ae_title="PACS_SCP"}

# Storage metrics
pacs_images_stored_total{sop_class="CT"}
pacs_storage_bytes_total{sop_class="CT"}
pacs_storage_latency_seconds{quantile="0.95"}

# Query metrics
pacs_queries_total{level="STUDY"}
pacs_query_latency_seconds{quantile="0.95"}

# Object pool metrics
pacs_pool_element_hits_total{}
pacs_pool_element_misses_total{}
pacs_pool_dataset_hits_total{}
pacs_pool_dataset_misses_total{}
pacs_pool_pdu_buffer_hits_total{}
pacs_pool_pdu_buffer_misses_total{}
```

### DICOM Metric Collectors

**Implementation**: Modular metric collectors following a plugin-compatible interface pattern for integration with external monitoring systems.

**Collectors**:
| Collector | Description | Metrics |
|-----------|-------------|---------|
| `dicom_association_collector` | Association lifecycle metrics | Active, peak, established, rejected, aborted, success ratio |
| `dicom_service_collector` | DIMSE operation metrics | Requests, success/failure, duration stats per operation |
| `dicom_storage_collector` | Storage and transfer metrics | Bytes sent/received, images stored/retrieved, throughput |

**Features**:
- Thread-safe collection using atomic counters
- Prometheus text exposition format support
- JSON export for REST API integration
- Configurable per-operation metric collection
- Object pool monitoring (element, dataset, PDU buffer pools)

**Usage**:
```cpp
#include <kcenon/pacs/monitoring/pacs_monitor.h>
using namespace kcenon::pacs::monitoring;

// Get the global monitor instance and set the AE title used in metric labels
auto& monitor = pacs_monitor::global_monitor();
pacs_monitor_config config;
config.ae_title = "PACS_SCP";
monitor.update_config(config);

// Collect all metrics
auto snapshot = monitor.get_metrics();
for (const auto& m : snapshot.metrics) {
    std::cout << m.name << ": " << m.value << "\n";
}

// Export to Prometheus format
std::string prometheus_output = monitor.to_prometheus();

// Register custom health checks
monitor.register_health_check("database", []() {
    return true;  // Replace with a real database probe
});

// Check overall health
bool healthy = monitor.check_health().is_healthy();
```

**Integration with IMonitor**:
The `pacs_monitor` class follows the same interface pattern as `IMonitor` from `common_system`, enabling seamless integration with the monitoring infrastructure:

```cpp
// Record custom metrics
monitor.record_metric("custom_gauge", 42.0);

// Run all registered health checks, with timing
auto result = monitor.check_health();
std::cout << "Health: " << (result.is_healthy() ? "OK" : "FAIL")
          << " (" << result.check_duration.count() << "ms)\n";
```

### Object Pool Memory Management

**Purpose**: Reduce allocation overhead and memory fragmentation for frequently used DICOM objects.

**Implementation**: Uses `ObjectPool` from `common_system` with RAII-based automatic pool return.

**Pooled Objects**:
| Object Type | Pool Size | Use Case |
|-------------|-----------|----------|
| `dicom_element` | 1024 | Tag parsing, data manipulation |
| `dicom_dataset` | 128 | Dataset construction, query results |
| `pooled_buffer` | 256 | Network PDU encoding/decoding |
| `presentation_data_value` | 128 | P-DATA-TF message handling |

**Usage**:
```cpp
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/core/pool_manager.h>
#include <kcenon/pacs/network/pdu_buffer_pool.h>

using namespace kcenon::pacs::core;
using kcenon::pacs::encoding::vr_type;

// Acquire pooled DICOM element
auto elem = make_pooled_element(tags::patient_name, vr_type::PN, "DOE^JOHN");

// Acquire pooled dataset
auto dataset = make_pooled_dataset();
dataset->set_string(tags::patient_id, vr_type::LO, "12345");

// Acquire pooled PDU buffer
auto buffer = kcenon::pacs::network::make_pooled_pdu_buffer(16384);

// Objects automatically return to pool when destroyed
```

**Performance Benefits**:
- Reduced memory fragmentation
- Better cache locality
- Lower GC pressure

No allocation latency measurement with and without the pools is recorded in the repository.

**Monitoring**:
```cpp
const auto& stats = pool_manager::get().element_statistics();
double hit_ratio = stats.hit_ratio();  // 0.0 - 1.0
```

### Distributed Tracing

**Span Types**:
- Association lifecycle
- DIMSE operation
- Storage operation
- Database query

### REST API Server

**Implementation**: REST API server using Crow web framework for PACS administration and monitoring.

**Features**:
- System health status and metrics endpoints
- Configuration management
- CORS support for web browser access
- Integration with `pacs_monitoring` module

**Classes**:
- `rest_server` - Main server class with async/sync modes
- `rest_server_config` - Configuration (port, CORS, TLS options)
- `rest_server_context` - Shared context for endpoints

**Endpoints**:

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/api/v1/system/status` | GET | System health status (via health_checker) |
| `/api/v1/system/metrics` | GET | DIMSE counters (`pacs_server`: C-STORE, C-FIND, associations) |
| `/api/v1/system/config` | GET | Current server configuration |
| `/api/v1/system/config` | PUT | Update configuration |
| `/api/v1/system/version` | GET | API version info |

**Example**:
```cpp
#include <kcenon/pacs/monitoring/health_checker.h>
#include <kcenon/pacs/web/rest_server.h>

using namespace kcenon::pacs::web;

// Configure and start REST server
rest_server_config config;
config.port = 8080;
config.concurrency = 4;
config.enable_cors = true;

rest_server server(config);
server.set_health_checker(std::make_shared<kcenon::pacs::monitoring::health_checker>());
server.start_async();  // Non-blocking

// Later: graceful shutdown
server.stop();
```

---

## Workflow Services

### Auto Prefetch Service

**Implementation**: Background service for automatically prefetching prior patient studies from remote PACS when patients appear in the modality worklist.

**Features**:
- Worklist-triggered prefetch: Automatically queues prefetch requests when patients appear in MWL
- Configurable selection criteria: Filter priors by modality, body part, lookback period
- Multi-source support: Can prefetch from multiple remote PACS servers
- Parallel processing: Uses thread_pool for concurrent prefetch operations
- Rate limiting: Prevents overloading remote PACS with requests
- Retry logic: Automatically retries failed prefetches with configurable delay
- Deduplication: Prevents duplicate prefetch requests for the same patient

**Classes**:
- `auto_prefetch_service` - Main service class for background prefetching
- `prefetch_service_config` - Service configuration options
- `prefetch_criteria` - Selection criteria for prior studies
- `prefetch_result` - Statistics for prefetch operations
- `prior_study_info` - Information about a prior study candidate
- `prefetch_request` - Request for prefetching patient priors

**Configuration Options**:

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `enabled` | bool | true | Enable/disable prefetch service |
| `prefetch_interval` | seconds | 300 | Interval between prefetch cycles |
| `max_concurrent_prefetches` | size_t | 4 | Maximum parallel prefetch operations |
| `lookback_period` | days | 365 | How far back to look for prior studies |
| `max_studies_per_patient` | size_t | 10 | Maximum priors per patient |
| `prefer_same_modality` | bool | true | Prefer priors with same modality |
| `rate_limit_per_minute` | size_t | 0 | Max prefetches per minute (0=unlimited) |

**Example**:
```cpp
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/workflow/auto_prefetch_service.h>

using namespace kcenon::pacs::workflow;

// `database` is an open kcenon::pacs::storage::index_database
// (see storage::index_database::open)

// Configure prefetch service
prefetch_service_config config;
config.prefetch_interval = std::chrono::minutes{5};
config.max_concurrent_prefetches = 4;
config.criteria.lookback_period = std::chrono::days{365};
config.criteria.max_studies_per_patient = 10;
config.criteria.prefer_same_modality = true;

// Add remote PACS sources
remote_pacs_config remote;
remote.ae_title = "ARCHIVE_PACS";
remote.host = "192.168.1.100";
remote.port = 11112;
config.remote_pacs.push_back(remote);

// Set callbacks
config.on_cycle_complete = [](const prefetch_result& result) {
    std::cout << "Prefetched " << result.studies_prefetched
              << " studies for " << result.patients_processed << " patients\n";
};

// Create and start service
auto_prefetch_service service{database, config};
service.start();

// Trigger prefetch for scheduled worklist items
auto worklist = database.query_worklist({});
if (worklist.is_ok()) {
    service.trigger_for_worklist(worklist.value());
}

// Manual prefetch for a specific patient
auto result = service.prefetch_priors("PATIENT123", std::chrono::days{180});

// Monitor statistics
auto stats = service.get_cumulative_stats();
std::cout << "Total prefetched: " << stats.studies_prefetched << "\n";

// Stop service
service.stop();
```

**Integration Points**:
- **MWL SCP**: Automatically notified when worklist queries complete
- **index_database**: Checks local storage before initiating prefetch
- **thread_pool**: Parallel C-MOVE operations
- **logger_adapter**: Audit logging for prefetch operations
- **monitoring_adapter**: Metrics for prefetch success/failure rates

### Task Scheduler Service

**Implementation**: Background service for scheduling and executing automated maintenance tasks including cleanup, archive, and data verification.

**Features**:
- Flexible scheduling: Interval-based, cron-like expressions, and one-time execution
- Built-in task types: Cleanup, Archive, Verification, Custom
- Task lifecycle management: Pause, Resume, Cancel, Trigger
- Execution history tracking with configurable retention
- Task persistence for recovery across restarts
- Statistics and monitoring capabilities
- Concurrent execution with configurable limits
- **Retry mechanism**: Automatic retry on failure with configurable attempts and delay
- **Timeout handling**: Per-task execution timeout with async execution support

**Classes**:
- `task_scheduler` - Main service class for scheduling and execution
- `task_scheduler_config` - Service configuration options
- `cleanup_config` - Configuration for storage cleanup tasks
- `archive_config` - Configuration for study archival tasks
- `verification_config` - Configuration for data integrity verification
- `scheduled_task` - Task definition with schedule and callbacks
- `cron_schedule` - Cron-like schedule expression

**Schedule Types**:

| Type | Description | Example |
|------|-------------|---------|
| `interval_schedule` | Fixed interval between executions | Every 1 hour |
| `cron_schedule` | Cron-like schedule with minute/hour/day | Daily at 2:00 AM |
| `one_time_schedule` | Single execution at specific time | 2025-12-15 03:00 |

**Task Types**:

| Type | Purpose | Configuration |
|------|---------|---------------|
| Cleanup | Remove old studies based on retention policy | `cleanup_config` |
| Archive | Move studies to archive storage | `archive_config` |
| Verification | Check data integrity (checksums, DB consistency) | `verification_config` |
| Custom | User-defined maintenance tasks | Custom callback |

**Configuration Options**:

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `enabled` | bool | true | Enable/disable scheduler |
| `auto_start` | bool | false | Start on construction |
| `max_concurrent_tasks` | size_t | 4 | Maximum parallel task executions |
| `check_interval` | seconds | 60 | Interval for checking due tasks |
| `persistence_path` | string | "" | Path for task persistence (empty=disabled) |

**Task Options (per scheduled_task)**:

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `timeout` | seconds | 0 | Maximum execution time (0=no limit) |
| `max_retries` | size_t | 0 | Number of retry attempts on failure |
| `retry_delay` | seconds | 60 | Delay between retry attempts |
| `priority` | int | 0 | Task priority (higher = more important) |
| `enabled` | bool | true | Enable/disable individual task |

**Example**:
```cpp
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/workflow/task_scheduler.h>

using namespace kcenon::pacs::workflow;

// `database` is an open kcenon::pacs::storage::index_database

// Configure scheduler
task_scheduler_config config;
config.max_concurrent_tasks = 4;
config.check_interval = std::chrono::seconds{60};

// Configure cleanup task
cleanup_config cleanup;
cleanup.default_retention = std::chrono::days{365};
cleanup.modality_retention["CR"] = std::chrono::days{180};
cleanup.modality_retention["CT"] = std::chrono::days{730};
cleanup.cleanup_schedule = cron_schedule::daily_at(2, 0);  // 2:00 AM
config.cleanup = cleanup;

// Configure archive task
archive_config archive;
archive.archive_after = std::chrono::days{90};
archive.destination_type = archive_destination_type::cloud_s3;
archive.destination = "s3://bucket/archive";
archive.verify_after_archive = true;
archive.archive_schedule = cron_schedule::daily_at(3, 0);  // 3:00 AM
config.archive = archive;

// Configure verification task
verification_config verification;
verification.check_checksums = true;
verification.check_db_consistency = true;
verification.verification_schedule = cron_schedule::weekly_on(0, 4, 0);  // Sunday 4:00 AM
config.verification = verification;

// Set callbacks
config.on_task_complete = [](const task_id& id, const task_execution_record& record) {
    std::cout << "Task " << id << " completed in "
              << record.duration()->count() << "ms\n";
};

config.on_task_error = [](const task_id& id, const std::string& error) {
    std::cerr << "Task " << id << " failed: " << error << "\n";
};

// Create and start scheduler
task_scheduler scheduler{database, config};
scheduler.start();

// Add custom task
auto custom_id = scheduler.schedule(
    "daily-backup",
    "Database Backup",
    cron_schedule::daily_at(1, 0),  // 1:00 AM
    []() -> std::optional<std::string> {
        // Perform backup
        return std::nullopt;  // Success
    }
);

// Task management
scheduler.pause_task(custom_id);
scheduler.resume_task(custom_id);
scheduler.trigger_task(custom_id);  // Execute immediately

// Get task info
auto task = scheduler.get_task(custom_id);
if (task) {
    std::cout << "Task: " << task->name << "\n";
    std::cout << "State: " << to_string(task->state) << "\n";
    std::cout << "Executions: " << task->execution_count << "\n";
}

// List all tasks
for (const auto& t : scheduler.list_tasks()) {
    std::cout << t.id << ": " << t.name << " [" << to_string(t.state) << "]\n";
}

// Get statistics
auto stats = scheduler.get_stats();
std::cout << "Scheduled: " << stats.scheduled_tasks << "\n";
std::cout << "Running: " << stats.running_tasks << "\n";
std::cout << "Total executions: " << stats.total_executions << "\n";

// Graceful shutdown
scheduler.stop(true);  // Wait for running tasks
```

**Cron Schedule Helpers**:
```cpp
// Every 15 minutes
auto every_15_min = cron_schedule::every_minutes(15);

// Every 4 hours
auto every_4_hours = cron_schedule::every_hours(4);

// Daily at 3:30 AM
auto daily = cron_schedule::daily_at(3, 30);

// Weekly on Sunday at 2:00 AM
auto weekly = cron_schedule::weekly_on(0, 2, 0);

// Parse cron expression
auto custom = cron_schedule::parse("0 2 * * 1-5");  // 2:00 AM weekdays
```

**Integration Points**:
- **index_database**: Query studies for cleanup/archive eligibility
- **file_storage**: Delete or archive DICOM files
- **thread_pool**: Parallel task execution
- **logger_adapter**: Audit logging for all task operations
- **monitoring_adapter**: Metrics for task success/failure rates

### Study Lock Manager

**Implementation**: Thread-safe lock manager for controlling concurrent access to DICOM studies during modifications, migrations, and other operations that require exclusive access.

**Features**:
- **Exclusive locks**: Prevent all other access to a study during modifications
- **Shared locks**: Allow concurrent read access while blocking exclusive locks
- **Migration locks**: High-priority locks for migration operations
- **Automatic expiration**: Locks can expire after a configured timeout
- **Token-based release**: Secure lock release using unique tokens
- **Force unlock**: Admin capability to forcibly release locks
- **Statistics tracking**: Lock acquisition, contention, and duration metrics
- **Event callbacks**: Notifications for lock acquisition, release, and expiration

**Classes**:
- `study_lock_manager` - Main class for managing study locks
- `study_lock_manager_config` - Configuration options
- `lock_token` - Unique token representing a held lock
- `lock_info` - Detailed information about a lock
- `lock_type` - Enumeration of lock types (exclusive, shared, migration)
- `lock_manager_stats` - Statistics for lock operations

**Lock Types**:
| Type | Description | Use Case |
|------|-------------|----------|
| `exclusive` | No other access allowed | Study modifications, deletions |
| `shared` | Read-only access allowed | Concurrent read operations |
| `migration` | Highest priority lock | HSM tier migrations |

**Example**:
```cpp
#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/workflow/study_lock_manager.h>

using namespace kcenon::pacs::workflow;

// Configure lock manager
study_lock_manager_config config;
config.default_timeout = std::chrono::minutes{30};
config.max_shared_locks = 100;
config.allow_force_unlock = true;

study_lock_manager manager{config};

// Acquire exclusive lock for modification
auto result = manager.lock("1.2.3.4.5", "Study update", "user123");
if (result.is_ok()) {
    auto token = result.value();

    // Perform modifications...

    // Release lock
    auto unlock_result = manager.unlock(token);
}

// Acquire shared lock for reading
auto shared_result = manager.lock(
    "1.2.3.4.5",
    lock_type::shared,
    "Read access",
    "viewer"
);

// Check if study is locked
if (manager.is_locked("1.2.3.4.5")) {
    auto info = manager.get_lock_info("1.2.3.4.5");
    if (info) {
        std::cout << "Locked by: " << info->holder << "\n";
        std::cout << "Duration: " << info->duration().count() << "ms\n";
    }
}

// Force unlock (admin operation)
auto force_result = manager.force_unlock("1.2.3.4.5", "Emergency release");

// Get lock statistics
auto stats = manager.get_stats();
std::cout << "Active locks: " << stats.active_locks << "\n";
std::cout << "Contentions: " << stats.contention_count << "\n";
```

**Configuration Options**:
| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `default_timeout` | seconds | 0 | Default lock timeout (0=no timeout) |
| `acquire_wait_timeout` | milliseconds | 5000 | Max time to wait for lock |
| `cleanup_interval` | seconds | 60 | Interval for expired lock cleanup |
| `auto_cleanup` | bool | true | Enable automatic expired lock cleanup |
| `max_shared_locks` | size_t | 100 | Maximum concurrent shared locks |
| `allow_force_unlock` | bool | true | Allow admin force unlock |

**Integration Points**:
- **thread_system**: Thread-safe operations via shared_mutex
- **common_system**: Result<T> pattern for error handling
- **logger_adapter**: Audit logging for lock operations
- **monitoring_adapter**: Lock contention and duration metrics

### Remote Node Manager (Connection Pooling)

**Implementation**: DICOM association connection pooling in the Remote Node Manager (`remote_node_manager`) for reusing established associations across multiple DIMSE operations.

**Features**:
- Per-node connection pools with `std::deque<pooled_association>` per node ID
- TTL-based expiration via `pool_connection_ttl` configuration (default: 300 seconds)
- Max pool size limits via `max_pool_connections_per_node` (default: 4)
- Acquire/release pattern: `acquire_association()` checks pool first, creates new if needed
- Thread safety: `std::mutex` guards all pool operations
- Graceful cleanup: pool connections released on node removal/shutdown
- Automatic validation: expired or disconnected associations are discarded on acquire

**Configuration Options**:

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `max_pool_connections_per_node` | `size_t` | 4 | Maximum pooled connections per remote node |
| `pool_connection_ttl` | `std::chrono::seconds` | 300 | Time-to-live for pooled connections |

**Example**:
```cpp
#include <kcenon/pacs/client/remote_node_manager.h>
#include <kcenon/pacs/network/association.h>
#include <kcenon/pacs/services/query_scp.h>

using namespace kcenon::pacs::client;

// `repo` is a std::shared_ptr<kcenon::pacs::storage::node_repository>
// that persists the registered nodes

// Configure remote node manager with connection pool settings
node_manager_config config;
config.local_ae_title = "MY_SCU";
config.max_pool_connections_per_node = 8;
config.pool_connection_ttl = std::chrono::seconds{600};

remote_node_manager manager{repo, config};

// Acquire association for a registered node ID (reuses pooled connection if available)
std::vector<std::string> sop_classes{
    std::string(kcenon::pacs::services::study_root_find_sop_class_uid)};
auto result = manager.acquire_association("REMOTE_PACS", sop_classes);
if (result.is_ok()) {
    auto assoc = std::move(result.value());

    // Perform DIMSE operations...

    // Return to pool for reuse (instead of closing)
    manager.release_association("REMOTE_PACS", std::move(assoc));
}
```

**Related Pooling Mechanisms**:

The PACS system also includes two other object pooling mechanisms:

| Pool | Location | Purpose |
|------|----------|---------|
| **Object Pool** | `src/core/pool_manager.cpp` | Pools `dicom_element` and `dicom_dataset` objects to reduce allocation overhead |
| **PDU Buffer Pool** | `src/network/pdu_buffer_pool.cpp` | Pools network buffers, PDV items, and P-DATA-TF PDUs for efficient network I/O |

See [Object Pool Memory Management](#object-pool-memory-management) for details on object pooling.

---

## Features Added in December 2025

| Feature | Description | Issue | In `v0.1.0` |
|---------|-------------|-------|-------------|
| Study Lock Manager | Thread-safe lock manager for concurrent access control | #208 | Yes |
| Task Scheduler Service | Automated task scheduling for cleanup, archive, and verification | #207 | Yes |
| Auto Prefetch Service | Automatic prior study prefetch based on worklist queries | #206 | Yes |
| Hierarchical Storage Management | Three-tier HSM with automatic age-based migration | #200 | Yes |
| Azure Blob Storage | Azure Blob storage backend (mock + full Azure SDK via `PACS_WITH_AZURE_SDK`) | #199 | Yes |
| Segmentation (SEG) and Structured Report (SR) | SEG/SR SOP classes for AI/CAD outputs with IOD validation | #187 | Yes |
| Radiation Therapy (RT) Modality | RT Plan, RT Dose, RT Structure Set support with IOD validation | #186 | Yes |
| RLE Lossless Codec | RLE compression codec (pure C++) | #182 | Yes |
| REST API Server | Web administration API with Crow framework | #194 | Yes |
| S3 Cloud Storage | S3-compatible storage backend (mock + full AWS SDK via `PACS_WITH_AWS_SDK`) | #198 | Yes |
| Thread System Migration | std::thread → thread_system | #153 | Yes |
| Network System V2 | Optional messaging_server integration | #163 | Yes |
| DIMSE-N Services | N-GET, N-ACTION, N-EVENT-REPORT, N-DELETE | #127 | Yes |
| Ultrasound Storage | US, US-MF SOP classes | #128 | Yes |
| XA Image Storage | XA, Enhanced XA, XRF SOP classes | #129 | Yes |
| Explicit VR Big Endian | Transfer syntax support | #126 | Yes |

---

## Error Handling

### Result<T> Pattern

**Implementation**: Unified error handling using `Result<T>` pattern from common_system, replacing exception-based error handling.

**Features**:
- Type-safe error propagation without exceptions
- Rich error information with code, message, module, and details
- Standardized PACS error codes (-700 to -799 range)
- Monadic operations (`map`, `and_then`, `or_else`) for error transformation
- Convenience macros for common patterns

**Error Code Categories**:

| Range | Category | Description |
|-------|----------|-------------|
| -700 to -719 | DICOM File | File operations, DICM prefix, meta info |
| -720 to -739 | DICOM Element | Element access, value conversion |
| -740 to -759 | Encoding | Encoding, decoding, compression |
| -760 to -779 | Network | Association, DIMSE, PDU |
| -780 to -799 | Storage | Store, retrieve, query operations |
| -800 to -819 | C-STORE Service | Storage SCP/SCU operations |
| -820 to -839 | C-FIND Service | Query SCP operations |
| -840 to -859 | C-MOVE/C-GET Service | Retrieve SCP operations |
| -860 to -869 | Verification Service | C-ECHO operations |
| -870 to -879 | MPPS Service | MPPS N-CREATE/N-SET operations |
| -880 to -889 | Worklist Service | Modality Worklist operations |
| -890 to -899 | General Service | Common service errors |

**Classes and Types** (in `include/kcenon/pacs/core/result.h`):
- `kcenon::pacs::Result<T>` - Result type alias
- `kcenon::pacs::VoidResult` - Result for void operations
- `kcenon::pacs::error_info` - Error information structure
- `kcenon::pacs::error_codes` - Standardized error codes

**Example**:
```cpp
#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/core/result.h>

using namespace kcenon::pacs::core;

// Reading a DICOM file with Result<T>
auto result = dicom_file::open("image.dcm");
if (result.is_ok()) {
    auto& file = result.value();
    std::cout << "SOP Class: " << file.sop_class_uid() << "\n";
} else {
    const auto& err = result.error();
    std::cerr << "Error " << err.code << ": " << err.message << "\n";
}

// Using monadic operations
auto sop_uid = dicom_file::open("image.dcm")
    .map([](const dicom_file& f) { return f.sop_instance_uid(); })
    .unwrap_or("unknown");

// Using PACS_ASSIGN_OR_RETURN macro (the first argument must name a declared variable)
kcenon::pacs::Result<std::string> get_patient_name(const std::filesystem::path& path) {
    dicom_file file;
    PACS_ASSIGN_OR_RETURN(file, dicom_file::open(path));
    return kcenon::pacs::Result<std::string>::ok(
        file.dataset().get_string(tags::patient_name));
}
```

---

## Planned Features

### Previously Planned, in `v0.1.0`

| Feature | Description | Phase | In `v0.1.0` |
|---------|-------------|-------|-------------|
| ~~Additional SOP Classes (PET/NM)~~ | NM, PET support | Phase 4 | Yes |
| ~~Additional SOP Classes (RT)~~ | RT Plan, RT Structure Set, etc. | Phase 4 | Yes |
| ~~DICOMweb (WADO-RS, STOW-RS, QIDO-RS)~~ | DICOMweb support per PS3.18 | Phase 4 | Yes |
| ~~AI Integration~~ | External AI service connector + result handler | Phase 4 | Yes |
| ~~Full AWS S3 SDK~~ | Production AWS SDK integration (`PACS_WITH_AWS_SDK`) | Phase 4 | Yes |
| ~~Full Azure SDK~~ | Production Azure SDK integration (`PACS_WITH_AZURE_SDK`) | Phase 4 | Yes |
| ~~Connection Pooling~~ | DICOM association reuse via `remote_node_manager` | Phase 4 | Yes |

### Phase 5: Enterprise Features (Future)

| Feature | Description | Target |
|---------|-------------|--------|
| Enhanced Metrics | Per-association timing | Phase 5 |

---

## Document History

| Version | Date | Author | Changes |
|---------|------|--------|---------|
| 1.0.0 | 2025-11-30 | kcenon | Initial release |
| 1.1.0 | 2025-12-04 | kcenon | Updated DIMSE status |
| 1.2.0 | 2025-12-07 | kcenon | Added: Thread migration, Network V2, DIMSE-N, Ultrasound, XA; Updated ecosystem integration |
| 1.3.0 | 2025-12-09 | raphaelshin | Added: S3 Cloud Storage (mock implementation) for Issue #198 |
| 1.4.0 | 2025-12-09 | raphaelshin | Added: REST API Server foundation with Crow framework for Issue #194 |
| 1.5.0 | 2025-12-09 | raphaelshin | Added: RLE Lossless codec for Issue #182; Updated compression codec status |
| 1.6.0 | 2025-12-10 | raphaelshin | Added: RT modality support (RT Plan, RT Dose, RT Structure Set) with IOD validation for Issue #186 |
| 1.7.0 | 2025-12-10 | raphaelshin | Added: SEG/SR support (Segmentation, Structured Reports) for AI/CAD integration for Issue #187 |
| 1.8.0 | 2025-12-12 | raphaelshin | Added: Azure Blob Storage (mock implementation) with block blob upload for Issue #199 |
| 1.9.0 | 2025-12-12 | raphaelshin | Added: Hierarchical Storage Management (HSM) with three-tier storage and automatic migration for Issue #200 |
| 2.0.0 | 2025-12-13 | raphaelshin | Added: Auto Prefetch Service for worklist-triggered prior study prefetch for Issue #206 |
| 2.1.0 | 2025-12-13 | raphaelshin | Added: Task Scheduler Service for automated cleanup, archive, and verification for Issue #207 |
| 2.2.0 | 2025-12-17 | raphaelshin | Added: Result<T> pattern for unified error handling, PACS error codes (-700 to -799) for Issue #308 |
| 2.3.0 | 2025-12-17 | raphaelshin | Added: Study Lock Manager for concurrent access control with exclusive/shared/migration locks for Issue #208 |
| 2.4.0 | 2025-12-17 | raphaelshin | Added: SIMD optimization infrastructure for byte swap operations (SSE/AVX/NEON) for Issue #313 |
| 2.5.0 | 2025-12-18 | raphaelshin | Added: Service-specific error codes (-800 to -899), unified Result<T> pattern for services module for Issue #325 |
| 2.6.0 | 2026-02-09 | raphaelshin | Fixed: Resolved version conflicts (0.1.9.0 → 0.2.0.0), updated Planned Features to reflect completed items (DICOMweb, AI Integration), aligned phase targets with PRD for Issue #673 |
| 2.7.0 | 2026-02-21 | raphaelshin | Moved: Connection Pooling from Phase 5 planned to Phase 4 completed. Added: Remote Node Manager Connection Pooling documentation with configuration options and examples for Issue #747 |

*Note: The Document History table above tracks revisions to this document itself (document revision version). The product version is specified in the header.*

---

*Document Version: 0.2.0.0*
*Created: 2025-11-30*
*Updated: 2026-02-09*
*Author: kcenon@naver.com*

