---
doc_id: "PAC-VAL-W03"
doc_title: "W03 Protected Patient Read API v2 Specification"
doc_version: "2.0.0"
doc_date: "2026-12-27"
doc_status: "Approved Contract Specification"
project: "pacs_system"
category: "Validation"
---

# W03 Protected Patient Read API v2 Specification

- **Work Item**: `kcenon/pacs_system#1389` (`[PHI W03] Specify patient read APIs and test cases`)
- **Contract Version**: `2.0` (`X-PACS-Contract-Version: 2.0`)
- **Opt-in Configuration**: `rest_server_config::protected_patient_read.enabled` (default `false` for backward compatibility; when enabled, missing OAuth2 middleware, disclosure policy evaluator, or `release_approvals.db` fails closed).

## 1. Mandatory Capability Discovery Before Sensitive Requests

Clients MUST authenticate and query `GET /api/v2/capabilities` before transmitting sensitive filter parameters or patient read requests (`T064`):

- If `/api/v2/capabilities` returns `404` (legacy v1 server), non-`200`, `protected_patient_reads != true`, or an incompatible `contract_version`, the client MUST stop immediately with `patient_request_count == 0` and MUST NOT fall back to `/api/v1/patients*`.

## 2. Endpoints

### `GET /api/v2/capabilities`
- **Auth**: Valid OAuth2 session with `exp > 0`; does not write a patient release approval.
- **Response (`200 OK`)**:
  ```json
  {
    "contract_version": "2.0",
    "protected_patient_reads": true,
    "endpoints": [
      "/api/v2/capabilities",
      "/api/v2/dashboard/counts",
      "/api/v2/patients",
      "/api/v2/patients/{patient_ref}"
    ],
    "max_limit": 100,
    "default_limit": 20,
    "supported_sorts": ["patient_id_asc", "patient_name_asc"],
    "supported_filters": [
      "patient_id",
      "patient_name",
      "birth_date",
      "birth_date_from",
      "birth_date_to",
      "sex"
    ],
    "legacy_patient_routes_closed": true,
    "direct_qido_closed": true
  }
  ```

### `GET /api/v2/dashboard/counts`
- **Auth & Approval**: Verified request context + single-snapshot scoped `SELECT COUNT(*)` + durable pre-transfer approval in `release_approvals.db` + RAII read lock released prior to audit/send.
- **Response (`200 OK`)**:
  ```json
  {
    "total_patients": 2,
    "total_studies": 3
  }
  ```
- **Invariants**: Zero `patient_record` allocations; zero patient or study rows returned. Keys are strictly `["total_patients", "total_studies"]`.

### `GET /api/v2/patients`
- **Query Parameters**:
  - `limit`: integer in `[1, 100]`, default `20`. Values `0`, `>100`, negative, non-numeric, or repeated `limit` keys MUST fail with `400 Bad Request`.
  - `offset`: unsigned 64-bit integer `>= 0` parsed via `std::from_chars`, default `0`. Negative, overflow (`18446744073709551616`), non-numeric, or repeated `offset` keys MUST fail with `400 Bad Request`.
  - `sort_by`: default `"patient_id_asc"`. Deterministic SQL tie-breaker is `ORDER BY patient_id ASC, patient_pk ASC`. Requesting a sort key on an unauthorized field (e.g. `sort_by=patient_name` for `U2`) MUST fail with `403 Forbidden`.
  - Optional filters: `patient_id`, `patient_name`, `birth_date`, `birth_date_from`, `birth_date_to`, `sex`. Repeated query keys fail with `400 Bad Request`. Filtering on an unpermitted field (e.g. `patient_name=SAMPLE*` for `U2`) fails with `403 Forbidden`.
- **Response (`200 OK`)**:
  ```json
  {
    "data": [
      {
        "patient_ref": "opaque-session-bound-ref",
        "patient_id": "TEST-001",
        "patient_name": "SAMPLE^A"
      }
    ],
    "pagination": {
      "count": 1,
      "total": 2
    }
  }
  ```
- **Field Omission & Empty Page Semantics**:
  - Unpermitted fields (e.g. `patient_name` for `U2`) and blocked keys (`pk`, `other_ids`, `ethnic_group`, `comments`) MUST be completely absent from every row object.
  - A valid query matching zero rows or an offset beyond `total` returns `200 OK` with `"data": []`, `"pagination": {"count": 0, "total": <total>}` (distinct from `403 Forbidden`).

### `GET /api/v2/patients/{patient_ref}`
- **Reference Binding**: `{patient_ref}` is an opaque token bound to `(session_id, subject, patient_pk, policy_revision)`. Raw `patient_id` or numeric `pk` is not accepted.
- **Response (`200 OK`)**: JSON object containing only the principal's allowed `detail_fields` (e.g., `patient_ref`, `patient_id`, `patient_name`, `birth_date` for `U1`; `patient_ref`, `patient_id` for `U2`; includes `sex` for `UA`).
- **Uniform Safe `404`**: Removed access in current session (`T004`, `T008`, `T013`–`T015`), foreign session reference (`T040`), unissued reference (`T041`), expired reference (`T042`), or deleted target (`T043`) MUST all return the identical `404 Not Found` body without leaking existence or record metadata.

## 3. Mandatory Headers, Limits, and Correlation

Every `/api/v2/*` response (success and error) MUST include:
- `Cache-Control: no-store`
- `Pragma: no-cache`
- `X-PACS-Contract-Version: 2.0`
- `X-PACS-Request-Ref: <request_ref>` (validated caller reference or server-generated opaque ID)

Every approved patient-data `200 OK` response (`/api/v2/dashboard/counts`, `/api/v2/patients`, `/api/v2/patients/{patient_ref}`) MUST include ONCE:
- `X-PACS-Release-Ref: <release_ref>` (bound to the single-use permit and durable row in `release_approvals.db`)

Denied or failed responses (`4xx`/`5xx`) MUST NOT emit `X-PACS-Release-Ref`.

### CORS Rules
- Single configured `cors_allowed_origins` origin only when non-empty (no wildcard with credentials).
- `Access-Control-Expose-Headers: X-PACS-Contract-Version, X-PACS-Request-Ref, X-PACS-Release-Ref`.

### Transport and Payload Limits
- Max header section bytes: `8192`
- Max request target/query bytes: `2048`
- Max page `limit`: `100`
- Max single response body bytes: `1048576` (`1 MiB`)
- Max concurrent protected-read connections: `64`
- Aggregate in-flight response byte budget: `16777216` (`16 MiB`)

## 4. Pre-Transfer Approval and Delivery State Machine

- **Outcomes**: `denied`, `sent`, `unconfirmed`, `approved_not_sent`, `partial`, `uncertain`, `no_request`
- **Delivery States**: `not_sent`, `partial`, `sent`, `unknown`
- **Single-Use Permit**: Binds snapshot generation, approved row IDs, approved field mask, recipient, policy revision, and expiry. Rechecked immediately before output and consumed once by the restricted writer.
- **Revocation / Emergency Cutoff**: `stop_protected_reads()` halts new approvals and in-flight permit consumption within `<= 100 ms` in-process (`<= 1000 ms` end-to-end).
- **Client Verification (`T058`–`T063`)**: Consumer MUST reject and suppress local disclosure (`salus_disclosures == 0`) if `X-PACS-Release-Ref` is missing, duplicated, mismatched against `X-PACS-Request-Ref`, from a prior session, or if local audit sync fails.
