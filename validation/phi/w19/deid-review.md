# De-Identification and External Processing Review (W19 / V72)

- **Issue Reference**: `kcenon/pacs_system#1403`
- **Base Revision**: `e69e1183a02de54f5ddad33689ac3e64e677a1ca`
- **Captured At (UTC)**: `2026-12-27T23:42:05Z`
- **Review Status**: `BLOCKED` (explicit human review required before claiming any de-identification release profile; external Salus processing blocked on `kcenon/salus-lang#580`–`#583`).

## 1. Server-Side De-Identification Surface (`pacs_security`)

| Surface | Current Capability | Residual Risk / Mandatory Review |
| --- | --- | --- |
| DICOM Basic Application Level Confidentiality Profile (PS3.15) | Implemented in `pacs_security` (`anonymizer`, UID remapping, date shifting) | Profile options (Clean Descriptors, Retain Safe Private) require explicit dataset-specific sign-off before external release |
| Free-text attributes (`PatientComments`, `StudyDescription`, `SeriesDescription`, `AnnotationText`) | Closed in protected web pilot (`403 ROUTE_CLOSED`); not exposed in `/api/v2/patients` | Free-text PHI scrubbing cannot be guaranteed by tag deletion alone; requires reviewed redaction policy |
| Private tags (odd groups) | Closed in protected web pilot | Unknown private tags MUST default to stripped/closed unless explicitly allowlisted |
| Structured Reports (`ContentSequence`) & SEG references | Closed in protected web pilot (`D24`) | Recursive sequence traversal and SR narrative review required before release |
| Rendered images & burned-in pixels (`BurnedInAnnotation`, secondary capture, US/OT) | WADO rendered/thumbnail endpoints closed in protected web pilot (`D17`) | Pixel-level masking/OCR verification is NOT automated; burned-in pixel PHI requires explicit human or validated pipeline review |

## 2. Independent Salus Processing

- **Status**: `BLOCKED` on `kcenon/salus-lang#580`–`#583` and open external review `kcenon/salus-lang#32`.
- **Rule**: No de-identification profile or external disclosure claim may be approved automatically; every release profile requires independent human privacy and clinical review.
