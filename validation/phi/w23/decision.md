# PHI Hardening Release Decision Record (W23 / V86)

- **Issue Reference**: `kcenon/pacs_system#1405` (`needs-manual-review`)
- **Base Revision**: `e69e1183a02de54f5ddad33689ac3e64e677a1ca`
- **Captured At (UTC)**: `2026-12-27T23:42:05Z`
- **Decision Status**: **`BLOCKED / ON HOLD (needs-manual-review)`**
- **Automatic Clinical, Regulatory, or Product Sign-Off**: **PROHIBITED (`false`)**

## 1. Decision Summary

1. **No automatic clinical, regulatory, or product release sign-off is granted.** All evidence collected across `W01`–`W12` and `W16`–`W19` uses synthetic test fixtures only (`synthetic_only: true`).
2. **Release Hold Maintained for Protected PHI Claims**: External Salus consumer verification (`kcenon/salus-lang#580`–`#583`, `W15`), external review (`kcenon/salus-lang#32`), 24-hour endurance (`W22 V81` / `D35`), hardware power and block-device loss testing (`W22 V82` / `D36`), live external peer/provider/collector verification (`W22 V83`), and independent human sign-off (`W23 #1405`) remain **blocked**.
3. **Safe Default Runtime Configuration for `pacs_system 2.0.0-rc.1`**:
   - `rest_server_config.protected_patient_read.enabled` remains **`false`** by default, preserving 100% backward compatibility with existing hosts, tests, and DICOM peers.
   - When explicitly enabled for controlled synthetic pilot evaluation, **`protected_read_implementation_profile::baseline_b`** remains the default implementation profile, with **`candidate_c` (`phi<std::string>`)** independently selectable as an opt-in pilot profile (`validation/phi/w18/pilot-decision.md`).

## 2. Authorized Human Reviewers Required to Lift Hold

- [ ] **PACS Release Owner** — verifies `release-manifest.json`, CI job outcomes, installation/rollback drills (`W18`), and operational runbooks.
- [ ] **Security & Privacy Reviewer** — verifies disclosure policy (`W01`), `release_approvals.db` durability/isolation (`W07`–`W09`), session isolation (`W12`), and de-identification boundaries (`W19 V72`).
- [ ] **Salus Integration Owner** — verifies `kcenon/salus-lang#580`–`#581`, `W15`, and `kcenon/salus-lang#32`.
- [ ] **Independent Reliability & Clinical/Compliance Reviewer** — verifies `W22` (`V79`–`V84`) resolution before any clinical or regulated deployment claim.

## 3. Supported Synthetic Environment vs Excluded Claims

- **Verified Synthetic Scope**: Isolated synthetic archive with ephemeral RS256 JWKS tokens, dedicated `WAL + synchronous = FULL` `release_approvals.db`, `/api/v2/*` patient counts/list/detail endpoints, real Chromium Playwright web client, and closed unverified REST v1 / QIDO / WADO routes.
- **Explicitly Excluded**: Production clinical PHI workloads, unverified W19 expansion surfaces (studies/series/instances/worklist/QIDO/WADO/DIMSE-N/AI/cloud/XDS/HL7/FHIR), power-loss crash recovery (`docs/DURABILITY.md`), and 24-hour growing-archive endurance (`D35`).

## 4. Residual Risks & Mandatory Reassessment Triggers

- **Residual Risks**: `file_storage` in-memory index RSS growth under 24-hour load (`426.39 MB` vs `64 MB` budget in `D35`), OS/power-loss WAL flush boundary (`D36`), `0xC001` vs `0xA7xx` resource-failure distinction (`D38`), Firefox/WebKit + manual assistive-technology testing (`D33`), and external Salus client correlation (`W13`–`W15`).
- **Mandatory Reassessment Triggers**: Any promotion of a W19 surface, modification of `rest_gate` / `protected_patient_read` / `release_approval_store` / `web/src/lib/session.ts`, change to default `enabled` or `implementation_profile`, or completion of `kcenon/salus-lang#580`–`#583` / `W22` requires regenerating evidence and conducting a fresh human review under `#1405`.
