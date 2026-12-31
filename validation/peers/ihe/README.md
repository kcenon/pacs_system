# Independent IHE XDS.b & ATNA Peers

External peers for validating `pacs_ihe_xds` (`document_source`, `document_consumer`,
`registry_query`) and `pacs_security` (`atna_service_auditor` + `atna_syslog_transport`
via `make_atna_xds_audit_sink`) over real HTTPS/mTLS and RFC 5425 TLS syslog.
They run as separate processes (locally or as containers in `compose.yaml`) and share
no PACS code (`validation/dcmtk/tests/test_ihe_xds.py` fails if any script imports
or references PACS implementation code).

## What runs where

| Component | Implementation | Transport / Schema | What it provides |
|-----------|----------------|--------------------|------------------|
| `gen_certs.sh` | OpenSSL CLI | X.509v3 PEM + SAN | Ephemeral root CA, server/client mTLS certs, separate WS-Security signer certs, and untrusted CA/client certs for negative TLS tests |
| `xds_peer.py` | Python stdlib HTTP/TLS + SQLite + OpenSSL CLI | SOAP 1.2 + MTOM + WS-Security + ebRIM/ebRS 3.0 over mTLS | Real ITI-41 Provide and Register (MTOM), ITI-18 Registry Stored Query (`FindDocuments`/`GetDocuments`), ITI-43 Retrieve Document Set (MTOM and inline base64), SQLite persistence (`registry.db`), binary repository storage, and fault/tamper endpoints |
| `atna_syslog_peer.py` | Python stdlib TLS socket + ElementTree | RFC 5425 octet-counting + RFC 5424 + DICOM PS3.15 / RFC 3881 `<AuditMessage>` | External OpenATNA-compatible Audit Record Repository receiving persistent multi-frame mTLS audit streams into `audit-events.jsonl` and framing/TLS errors into `errors.jsonl` |

## Peer qualification

Before running `pacs_ihe_network_tests`, `validation/dcmtk/tests/ihe_xds_probe.py`
qualifies both peers using zero PACS code:

1. `ihe.peer.xds-mtls`: submits, queries, and retrieves a document through `xds_peer.py`
   using `curl` + `openssl` CLI only, and verifies mTLS rejects untrusted client certificates.
2. `ihe.peer.atna-tls`: delivers two RFC 3881 XML audit messages in a persistent RFC 5425
   TLS session through `atna_syslog_peer.py` using Python stdlib sockets, and verifies mTLS
   rejects untrusted client certificates.

If either peer fails qualification, PACS network cases are recorded as `blocked` so a peer
defect cannot masquerade as a passing or failing product test.

## Running

Local subprocess execution against a build directory:

```bash
python3 validation/dcmtk/tests/ihe_xds_probe.py \
    --build-dir /path/to/build \
    --output /tmp/ihe-xds \
    --source-revision "$(git rev-parse HEAD)" \
    --source-digest working-tree
```

Containerized multi-service Compose execution (with an image built from `validation/dcmtk/Dockerfile`):

```bash
PACS_VALIDATION_IMAGE=pacs-validation \
  docker compose -f validation/peers/ihe/compose.yaml --profile validate up --abort-on-container-exit
```

## What this does not cover

These remain recorded gaps under `ihe` in `validation/dcmtk/features.json`:

- WS-Security canonicalization still uses `urn:kcenon:xds:c14n:pugixml-format-raw-v1` rather
  than W3C Exclusive XML Canonicalization (`http://www.w3.org/2001/10/xml-exc-c14n#`), and
  response `BinarySecurityToken` verification checks digest/signature integrity without
  X.509 trust-chain validation.
- The high-level `pacs_services` classes (`imaging_document_source::publish_document`,
  `imaging_document_consumer::query_registry`, and `retrieve_document`) remain local stubs
  returning success without issuing SOAP/MTOM network calls; network transport lives in
  `pacs_ihe_xds`.
