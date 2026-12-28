# PHI Pilot Decision Record (W18 / V66)

- **Issue Reference**: `kcenon/pacs_system#1402`
- **Base Revision**: `e69e1183a02de54f5ddad33689ac3e64e677a1ca`
- **Captured At (UTC)**: `2026-12-27T23:42:05Z`
- **Synthetic Only**: `true`
- **Production / Clinical Approval**: **NONE — A passing synthetic pilot grants no production, clinical, or regulatory approval.**

## Pinned Environment & Configuration

| Component | Value |
| --- | --- |
| Default `rest_server_config.protected_patient_read.enabled` | `false` (backward-compatible opt-in) |
| Default opt-in `implementation_profile` | `protected_read_implementation_profile::baseline_b` |
| Opt-in Candidate C profile | `protected_read_implementation_profile::candidate_c` |
| `index.db` schema | `v1..v9` (SQLite WAL, `synchronous = NORMAL`, unchanged) |
| `release_approvals.db` schema | `v2` (SQLite WAL, `synchronous = FULL`, `foreign_keys = ON`) |
| Policy revision | `synthetic_1` |
| Browser test runner | Playwright `1.64.1` (real Chromium, zero request mocking) |

## Per-Candidate Decision

| Candidate | Decision | Evidence Summary | Default Profile? |
| --- | --- | --- | --- |
| Baseline A (`/api/v1/patients*`) | Superseded for protected pilot | Unscoped, materializes full patient table on counts, no read approvals (`validation/phi/w02/baseline.json`) | Legacy opt-out only (`enabled=false`) |
| Protected Baseline B | **Retained as default protected profile** | Meets all W03/W08/W09/W12/W16/W17/W18 invariants (`0` count rows, `FULL`-sync approval before output, `<= 100 ms` in-process / `<= 1000 ms` E2E emergency stop, `<= 30 s` rollback) | **Yes** (`baseline_b`) |
| Pilot Candidate C (`phi<std::string>`) | `RETAINED_OPT_IN_DEFAULT_STAYS_B` | 8/8 compile-time sink rejections (`validation/phi/w11/diagnostics.json`), 64/64 HTTP/audit parity (`validation/phi/w11/parity.json`), `0` extra `patient_name` heap copies (`validation/phi/w17/change-bc.csv`); `baseline_b` remains the conservative default | No (explicit opt-in) |

## Blocked / Deferred Conditions

1. **External Salus Round-Trips (`W13`–`W15`)**: Blocked on `kcenon/salus-lang#580` and `kcenon/salus-lang#581` (`validation/phi/w15/*.json`).
2. **Full Validation & Endurance (`W22`)**: Official 24-hour endurance (`V81`), hardware power/device loss (`V82`), and external live peers (`V83`) remain `blocked` (`validation/phi/w22/*.json`).
3. **Human Release Review (`W23`, `needs-manual-review`)**: Release remains strictly `ON HOLD` pending authorized human reviewers (`validation/phi/w23/decision.md`).

## Residual Scope, Responsible Roles, and Retest Triggers

- **Residual Scope**: Non-patient PHI surfaces (studies, series, instances, worklist, QIDO/WADO, annotations, jobs, routing, DIMSE-N, external exchanges) remain closed (`403 ROUTE_CLOSED`) in protected pilot mode and are tracked in `validation/phi/w19/*`.
- **Responsible Roles**: PACS Security Maintainer, Storage/Durability Maintainer, Web Frontend Maintainer, Salus Integration Owner, and Independent Release Reviewer.
- **Mandatory Retest Triggers**: Any change to `scoped_patient_storage`, `release_approval_store`, `rest_gate`, `phi_patient_model.h`, `web/src/lib/session.ts`, `web/src/api/client.ts`, OAuth2/JWKS verification, or enabling any W19 expansion surface requires re-running `W04`–`W18` verification gates before promotion.
