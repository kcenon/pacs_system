---
doc_id: "PAC-SECU-002"
doc_title: "Security Module Documentation"
doc_version: "0.1.2"
doc_date: "2026-12-21"
doc_status: "Released"
project: "pacs_system"
category: "SECU"
---

# Security Module Documentation

> **SSOT**: This document is the single source of truth for **Security Module Documentation**.

> **Version:** 0.1.1.0
> **Last Updated:** 2025-12-11
> **Language:** **English**

---

## Table of Contents

- [Overview](#overview)
- [Access Control Model](#access-control-model)
- [Roles and Permissions](#roles-and-permissions)
- [DICOM Integration](#dicom-integration)
- [AE Title Authentication](#ae-title-authentication)
- [Audit Logging](#audit-logging)
- [TLS Transport and Zero-Downtime Rotation](#tls-transport-and-zero-downtime-rotation)
- [REST API Authentication](#rest-api-authentication)
- [Configuration](#configuration)

---

## Overview

The PACS Security Module provides Role-Based Access Control (RBAC) to secure system resources, including DICOM data, audit logs, and system configuration. It integrates with the `pacs_web` module to enforce permissions on REST API endpoints.

## Access Control Model

The system uses a standard RBAC model where:
1.  **Users** are assigned one or more **Roles**.
2.  **Roles** grants a set of **Permissions**.
3.  **Permissions** consist of a **ResourceType** and an **Action**.

### Resource Types

| Resource Type | Description |
|---------------|-------------|
| `Study`       | DICOM Studies, Series, and Images |
| `Metadata`    | Patient and Study metadata (PHI) |
| `System`      | System configuration and service management |
| `Audit`       | Security and operation audit logs |
| `User`        | User and Role management |

### Actions

| Action | Bitmask | Description |
|--------|---------|-------------|
| `Read` | `0x01`  | View or query resources |
| `Write`| `0x02`  | Create or modify resources |
| `Delete`| `0x04` | Remove resources |
| `Export`| `0x08` | Download or transfer resources |
| `Full` | `0xFF`  | All actions |

## Roles and Permissions

The system comes with the following independent pre-defined roles:

### `Viewer`
*   **Purpose**: Clinical viewing only.
*   **Permissions**: 
    *   `Study`: Read
    *   `Metadata`: Read

### `Technologist`
*   **Purpose**: Acquiring images and updating study status.
*   **Permissions**:
    *   `Study`: Read, Write
    *   `Metadata`: Read, Write

### `Radiologist`
*   **Purpose**: Diagnosis and Reporting.
*   **Permissions**:
    *   `Study`: Full (Read, Write, Delete, Export)
    *   `Metadata`: Read, Write

### `Administrator`
*   **Purpose**: User management and system configuration.
*   **Permissions**:
    *   `System`: Full
    *   `User`: Full
    *   `Audit`: Full
    *   `Role`: Full
    *   `Study`: Full (Access to all data)

## DICOM Integration

The security module integrates with the DICOM server to enforce access control on DICOM operations. Each DICOM operation is mapped to a resource type and action.

### DICOM Operation Mapping

| DICOM Operation | Resource Type | Action | Description |
|-----------------|---------------|--------|-------------|
| C-STORE | `Study` | Write | Store images/studies |
| C-FIND | `Metadata` | Read | Query studies/patients |
| C-MOVE | `Study` | Export | Move/retrieve studies |
| C-GET | `Study` | Read + Export | Retrieve studies |
| C-ECHO | `System` | Execute | Verification |
| N-CREATE | `Study` | Write | Create objects |
| N-DELETE | `Study` | Delete | Delete objects |

### Usage with DICOM Server

```cpp
// Create access control manager
auto acm = std::make_shared<access_control_manager>();
acm->set_storage(storage);

// Configure DICOM server with access control
dicom_server_v2 server(config);
server.set_access_control(acm);
server.set_access_control_enabled(true);

// Register AE Titles to users
acm->register_ae_title("CT_SCANNER_AE", "user_id_123");
acm->register_ae_title("PACS_WORKSTATION", "user_id_456");
```

## AE Title Authentication

DICOM clients are authenticated by mapping AE Titles to user accounts. When a DICOM association is established, the calling AE Title is looked up to determine the user context.

### Registering AE Titles

```cpp
// Register an AE Title to a user
acm->register_ae_title("MODALITY_AE", "user_id");

// Unregister an AE Title
acm->unregister_ae_title("MODALITY_AE");

// Get user by AE Title
auto user_opt = acm->get_user_by_ae_title("MODALITY_AE");
```

### Anonymous Access

If an AE Title is not registered, the client receives an anonymous context with no permissions. This effectively blocks unauthorized DICOM clients when access control is enabled.

## Audit Logging

The security module supports audit logging for access control decisions. Register a callback to receive notifications for all permission checks.

```cpp
acm->set_audit_callback(
    [](const user_context& ctx, DicomOperation op, const AccessCheckResult& result) {
        // Log the access attempt
        logger.info("User {} attempted {} - {}",
            ctx.user().username,
            to_string(op),
            result.allowed ? "ALLOWED" : "DENIED: " + result.reason);
    });
```

## TLS Transport and Zero-Downtime Rotation

DICOM network transport security is configured via `kcenon::pacs::network::tls_config`
(`include/kcenon/pacs/network/tls_config.h`), supporting TLS 1.2 (`standard_tls12`) and
TLS 1.3 (`messaging_tls13`) per DICOM PS3.15 and BCP 195 (`non_downgrading=true`):

- **Server creation**: When `server_config::tls.enabled == true`, `dicom_server_v2::start()`
  calls `detail::make_tls_server()`, which constructs a `tls_policy_config` and delegates
  to `kcenon::network::facade::tcp_facade::create_server_secure()`.
- **Zero-downtime certificate rotation**: `dicom_server_v2::reload_tls(const tls_config& new_tls)`
  delegates to `detail::reload_tls_server()` (`include/kcenon/pacs/network/detail/tls_server.h`)
  and `i_protocol_server::reload_tls()`, performing off-mutex `SSL_CTX` construction and an
  atomic context swap while existing associations stay connected. Runtime mutation of
  `verify_peer` during reload is rejected; new handshakes present the rotated certificate.

## REST API Authentication

REST endpoints and DICOMweb routes under `rest_server` are guarded by OAuth 2.0 / JWT
validation (`include/kcenon/pacs/web/auth/oauth2_middleware.h`, `jwks_provider.h`,
`jwt_validator.h`) requiring bearer scopes `pacs.read`, `pacs.write`, or `pacs.admin`.
When OAuth 2.0 middleware is enabled, legacy `X-User-ID` headers are ignored; `pacs_server`
refuses `--http-rest-api` unless OAuth 2.0 is configured.

## Anonymization Cryptography

The anonymizer implements cryptographic operations for DICOM de-identification. These operations require OpenSSL and are conditionally compiled when `PACS_WITH_DIGITAL_SIGNATURES` is enabled.

### Hash Algorithm: SHA-256

The `hash_value()` method produces a deterministic, one-way hash of a DICOM attribute value using SHA-256 via the OpenSSL EVP interface.

| Property | Value |
|----------|-------|
| Algorithm | SHA-256 (OpenSSL EVP_sha256) |
| Output | Hex-encoded 64-character string |
| Salt | Configurable via `set_hash_salt()` |
| Use case | Research linkage, pseudonymization |

**Salt configuration:**

```cpp
anonymizer anon(anonymization_profile::gdpr_compliant);
anon.set_hash_salt("my-site-specific-salt");
```

When a salt is set, it is prepended to the value before hashing: `SHA-256(salt + value)`. This prevents cross-site linkage attacks on hashed identifiers.

### Encryption Algorithm: AES-256-GCM

The `encrypt_value()` method encrypts a DICOM attribute value using AES-256-GCM, providing both confidentiality and authenticated integrity protection.

| Property | Value |
|----------|-------|
| Algorithm | AES-256-GCM (OpenSSL EVP_aes_256_gcm) |
| Key size | 32 bytes (256 bits) |
| IV size | 12 bytes (CSPRNG via `RAND_bytes`) |
| Auth tag | 16 bytes (128-bit GCM tag) |
| Output format | Hex-encoded: `IV \|\| ciphertext \|\| tag` |
| Conditional build | Requires `PACS_WITH_DIGITAL_SIGNATURES` |

**Key configuration:**

```cpp
std::array<uint8_t, 32> key = /* 32-byte secret key */;
anonymizer anon(anonymization_profile::gdpr_compliant);
auto result = anon.set_encryption_key(key);
if (!result) {
    // handle error: invalid key length
}
```

A fresh 12-byte IV is generated using a cryptographically secure random number generator (`RAND_bytes`) for each call to `encrypt_value()`. The 16-byte GCM authentication tag is appended after the ciphertext in the output, enabling integrity verification on decryption.

**Output format:**

```
[12 bytes IV][variable ciphertext][16 bytes GCM tag]
→ hex-encoded as a single string
```

### Conditional Compilation

Both `hash_value()` and `encrypt_value()` depend on OpenSSL. They are compiled only when the `PACS_WITH_DIGITAL_SIGNATURES` CMake feature is enabled:

```cmake
vcpkg_check_features(... pacs-digital-signatures PACS_WITH_DIGITAL_SIGNATURES)
```

Without this feature, calling `encrypt_value()` returns an error result indicating OpenSSL is not available.

---

## Configuration

Security is configured via the `AccessControlManager`.

### Basic Setup

```cpp
auto storage = std::make_shared<sqlite_security_storage>("security.db");
access_control_manager acm;
acm.set_storage(storage);
```

### Full Configuration Example

```cpp
// 1. Create storage and access control manager
auto storage = std::make_shared<sqlite_security_storage>("security.db");
auto acm = std::make_shared<access_control_manager>();
acm->set_storage(storage);

// 2. Create users
User technologist;
technologist.id = "tech001";
technologist.username = "ct_scanner";
technologist.active = true;
technologist.roles.push_back(Role::Technologist);
acm->create_user(technologist);

// 3. Map AE Titles
acm->register_ae_title("CT_SCANNER", "tech001");

// 4. Set up audit logging
acm->set_audit_callback([](const auto& ctx, auto op, const auto& result) {
    // Custom audit logging
});

// 5. Configure DICOM server
dicom_server_v2 server(config);
server.set_access_control(acm);
server.set_access_control_enabled(true);

// 6. Start server
server.start();
```
