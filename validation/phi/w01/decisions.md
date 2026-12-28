---
doc_id: "PAC-VAL-W01"
doc_title: "W01 Patient Disclosure Policy and Decision Table"
doc_version: "1.0.0"
doc_date: "2026-12-27"
doc_status: "Approved Synthetic Pilot Policy"
project: "pacs_system"
category: "Validation"
---

# W01 Patient Disclosure Policy and Decision Table

- **Work Item**: `kcenon/pacs_system#1387` (`[PHI W01] Define patient disclosure policy`)
- **Policy Revision**: `synthetic_1`
- **Base Source Revision**: `69b7941ebea0c1defe8327ec11cf36911b143012`
- **Data Classification**: Synthetic fixtures only (`TEST-001`..`TEST-003`, subjects `U1`, `U2`, `U0`, `UD`, `UA`). Production deployment remains disabled by default (`protected_patient_read.enabled = false`).
- **Independent Review Status**: Ready for independent test verification under `V01` and `V02`.

## 1. Trusted Request Context Specification

Every `/api/v2/*` request passes through `rest_gate` before any protected handler executes. The gate MUST construct an immutable `verified_request_context` and discard the raw bearer token before handing control to handlers:

| Context Field | Source & Requirement | Failure Behavior |
|---|---|---|
| `subject` | Verified JWT `sub` (non-empty) | `401 Unauthorized` |
| `session_id` | Verified JWT `jti` or session binding claim (non-empty) | `401 Unauthorized` |
| `expires_at` | Mandatory JWT `exp > 0` within bounded clock skew; missing `exp` is rejected | `401 Unauthorized` |
| `revocation_status` | Checked against session/token revocation registry before handler entry | `401 Unauthorized` |
| `organization` | Verified tenant/organization claim when policy requires tenant matching | `403 Forbidden` |
| `purpose` | Explicit purpose claim/header validated against policy (`test_read`) | `403 Forbidden` |
| `recipient` | Explicit recipient claim/header validated against policy (`test_client`) | `403 Forbidden` |
| `policy_revision` | Must match active policy revision (`synthetic_1`) | `503 Service Unavailable` |
| `raw_bearer_token` | Never stored in `verified_request_context`, logs, or approval rows | N/A (dropped at gate) |

## 2. Principal Disclosure Matrix (`synthetic_1`)

Permission checks separate **aggregate counts**, **list read**, **detail read**, **filtering**, and **sorting**. Unresolved authority denies disclosure (`fail-closed`).

| Principal | Operation Scope | Visible Patients | Visible Studies (Counts) | Allowed List Fields | Allowed Detail Fields | Allowed Filters | Allowed Sorts |
|---|---|---|---|---|---|---|---|
| `U1` | Counts, List, Detail | `P1`, `P3` (2) | `S1`, `S2`, `S4` (3) | `patient_ref`, `patient_id`, `patient_name` | `patient_ref`, `patient_id`, `patient_name`, `birth_date` | `patient_id`, `patient_name`, `birth_date`, `birth_date_from`, `birth_date_to` | `patient_id_asc`, `patient_name_asc` |
| `U2` | Counts, List, Detail | `P2`, `P3` (2) | `S3` (1) | `patient_ref`, `patient_id` | `patient_ref`, `patient_id` | `patient_id` (filters on `patient_name` -> `403`) | `patient_id_asc` (`sort_by=patient_name` -> `403`) |
| `U0` | Counts, List (0 rows) | None (0) | None (0) | `patient_ref`, `patient_id` | `patient_ref`, `patient_id` | `patient_id` | `patient_id_asc` |
| `UD` | Operation denied | Denied | Denied | Denied (`403`) | Denied (`403`) | Denied (`403`) | Denied (`403`) |
| `UA` | Counts, List, Detail | `P1`, `P2`, `P3` (3) | `S1`, `S2`, `S3`, `S4` (4) | `patient_ref`, `patient_id`, `patient_name` | `patient_ref`, `patient_id`, `patient_name`, `birth_date`, `sex` | All supported v2 patient filters | `patient_id_asc`, `patient_name_asc` |

### Blocked Keys

The following fields MUST NEVER appear in `/api/v2/dashboard/counts`, `/api/v2/patients`, or `/api/v2/patients/{patient_ref}` responses, regardless of principal:
- `pk`
- `other_ids`
- `ethnic_group`
- `comments`

Legitimate omitted fields (for example `patient_name`, `birth_date`, and `sex` for `U2`) MUST be omitted from JSON objects rather than serialized as `""` or `null`.

## 3. Decision Table (Fail-Closed Authority, Expiry, Revocation, and Fault Handling)

| Condition | HTTP Status | Error Code | `Cache-Control` | Durable Approval Written | Protected Bytes Sent | Notes |
|---|---|---|---|---|---|---|
| Missing/invalid token or missing `exp <= 0` | `401` | `UNAUTHORIZED` | `no-store` | `0` | `0` | Includes `T044`, `T045`; pre-denied before approval |
| Expired or revoked session | `401` | `SESSION_EXPIRED` | `no-store` | `0` | `0` | Checked at gate and rechecked prior to permit consumption |
| Denied operation (`UD`), disallowed purpose, disallowed recipient, or unpermitted filter/sort | `403` | `FORBIDDEN` | `no-store` | `0` | `0` | Covers `T016`-`T020`, `T038`, `T039`, `T046`, `T047` |
| Invalid `limit` (`0`, `101`, non-numeric, repeated key) or invalid `offset` (`-1`, `u64` overflow) | `400` | `INVALID_PARAMETER` | `no-store` | `0` | `0` | Strict `std::from_chars` validation; covers `T032`-`T037` |
| Foreign, unissued, expired, permission-removed, or target-deleted `patient_ref` | `404` | `NOT_FOUND` | `no-store` | `0` | `0` | Identical status and message prevents existence oracle (`T004`, `T008`, `T013`-`T015`, `T040`-`T043`) |
| Policy evaluator unavailable or revision mismatch | `503` | `POLICY_UNAVAILABLE` | `no-store` | `0` | `0` | Covers `T048`; ingestion unaffected |
| Approval store rejected commit (`audit_rejected_before_commit`) | `503` | `APPROVAL_UNAVAILABLE` | `no-store` | `0` | `0` | Covers `T049`, `T051`, `T053` |
| Approval write outcome unknown (`audit_acknowledgement_lost`) | `503` | `APPROVAL_UNCONFIRMED` | `no-store` | `unconfirmed` (`reconcile=true`) | `0` | Covers `T050`, `T052`, `T054`; reconciled by `event_key` |
| Serialization failure after durable approval | `500` | `INTERNAL_ERROR` | `no-store` | `1` (`delivery=not_sent`) | `0` | Outcome updated to `not_sent` (`T055`) |
| Transport interruption after first bytes | `200` (truncated) | N/A | `no-store` | `1` (`delivery=partial`) | Approved prefix only | Outcome updated to `partial` with `reconcile=true` (`T056`) |
| Connection lost before client decode and final record | `null` | N/A | N/A | `1` (`delivery=unknown`) | Within approved scope | Outcome updated to `unknown` with `reconcile=true` (`T057`) |
| Emergency stop active (`stop_protected_reads()`) | `503` | `PROTECTED_READS_STOPPED` | `no-store` | `0` | `0` | Atomic flag cuts off new disclosures and in-flight permit consumption |

## 4. Approval Durability, Physical Isolation, and Retention

- **Main Index Isolation**: `index.db` retains `WAL` + `synchronous = NORMAL` and schema `v1..v9` unchanged so `C-STORE` and `STOW-RS` archival throughput and existing readers remain unaffected.
- **Dedicated Approval Store**: `release_approvals.db` uses `WAL + synchronous = FULL + foreign_keys = ON` (`PRAGMA synchronous == 2` verified on open) with `release_approvals` and `release_scopes` committed in a single `IMMEDIATE` transaction.
- **Durability Boundary**: `synchronous = FULL` provides process-crash durability for committed approvals and outcomes; operating-system or storage-device power loss guarantees follow `docs/DURABILITY.md` and hardware sync behavior (tested separately as `blocked` for `V82`).
- **Scope Table Isolation**: `/api/v1/audit/*` reads only `index.db` (`audit_log`) and has no connection or handle to `release_approvals.db`. Only authorized audit reviewers can reconstruct `release_scopes` during the configured retention window.
- **Sanitized Logs**: General logs, `commands.jsonl`, `browser.seed.log`, Prometheus `/metrics`, and error payloads MUST NOT retain `patient_name`, bearer tokens, raw query parameters, or response bodies.

## 5. Emergency Access, Ingestion Quarantine, and Synthetic Allowlist Boundary

- **Emergency Shutdown**: `rest_server::stop_protected_reads()` flips an atomic shutdown guard that immediately halts new `/api/v2/*` disclosures and pre-write permit confirmations while preserving completed audit history and DICOM storage files.
- **Ingestion Quarantine & Independence**: `C-STORE` and `STOW-RS` write into `file_storage` and `index.db` independently of `release_approvals.db` and the policy evaluator. Failures in protected patient reads never drop or corrupt incoming DICOM objects.
- **No Production Synthetic Allowlist**: The synthetic policy `synthetic_1`, test subjects (`U1`, `U2`, `U0`, `UD`, `UA`), and fixtures (`TEST-001`..`TEST-003`) exist strictly in test fixtures and validation harnesses and MUST NOT be hard-coded into production server defaults.
