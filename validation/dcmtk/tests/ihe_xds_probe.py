#!/usr/bin/env python3
"""Live network + mTLS IHE XDS.b & RFC 5425 ATNA probe against external peers (#1325).

Starts (or connects to) external HTTPS/mTLS XDS.b registry/repository and RFC 5425
TLS syslog ATNA peers in validation/peers/ihe/, qualifies both peers using zero
PACS code, runs pacs_ihe_network_tests [ihe-network], and cross-checks Catch2
results against independent peer state (registry.db, repository blobs, request logs,
TLS error logs, and audit-events.jsonl).
"""
import argparse
import base64
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import sqlite3
import ssl
import subprocess
import sys
import time
import uuid
import xml.etree.ElementTree as ET

from pydicom.dataset import Dataset, FileMetaDataset

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'validation/dcmtk'))
from run import Validation, require

IHE_PEERS = ROOT / 'validation/peers/ihe'
GEN_CERTS = IHE_PEERS / 'gen_certs.sh'
XDS_PEER = IHE_PEERS / 'xds_peer.py'
ATNA_PEER = IHE_PEERS / 'atna_syslog_peer.py'

CT_IMAGE = '1.2.840.10008.5.1.4.1.1.2'
EXPLICIT_LE = '1.2.840.10008.1.2.1'
C14N_URI = 'urn:kcenon:xds:c14n:pugixml-format-raw-v1'
STATUS_SUCCESS = 'urn:oasis:names:tc:ebxml-regrep:ResponseStatusType:Success'

NET_CASES = {
    'XDS-I.b KOS ITI-41 submit, ITI-18 query, ITI-43 MTOM retrieve, and external ATNA TLS audit round-trip': 'kos-roundtrip',
    'ITI-41 multi-document submission, ITI-18 creation-time filter, and ITI-43 inline base64 retrieval': 'multi-doc-and-filter',
    'ITI-18 FindDocuments returns empty set for unknown patient with success ATNA audit': 'unknown-patient',
    'ITI-43 missing document returns not-found error and failure ATNA audit': 'missing-document',
    'ITI-41 conflicting hash duplicate submission is rejected without corrupting registry state': 'duplicate-conflict',
    'ITI-41 and ITI-18 SOAP Fault HTTP 500 responses fail cleanly with failure ATNA audit': 'soap-fault',
    'ITI-43 tampered signature, ITI-18 unsigned response, and malformed MTOM are rejected with failure ATNA audit': 'signature-and-mtom-errors',
    'mTLS rejects untrusted server CA and untrusted client certificate with transport TLS error and failure ATNA audit': 'mtls-rejection',
}

AUDIT_MAP = {
    'ITI-41': ('110106', 'C', 'ITI-41'),
    'ITI-18': ('110112', 'E', 'urn:ihe:iti:2007:RegistryStoredQuery'),
    'ITI-43': ('110107', 'R', 'ITI-43'),
}


def wait_for_file(path: Path, proc=None, timeout_s=15.0):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f'Peer exited prematurely with code {proc.returncode}')
        if path.exists() and path.read_text(encoding='utf-8').strip():
            return path.read_text(encoding='utf-8').strip()
        time.sleep(0.05)
    raise RuntimeError(f'Timed out waiting for readiness file {path}')


def load_jsonl(path: Path) -> list:
    if not path.exists():
        return []
    return [json.loads(line) for line in path.read_text(encoding='utf-8').splitlines() if line.strip()]


def build_independent_signed_xml(action: str, body_id: str, body_xml: str, extra_ns: str, cert_pem: Path, key_pem: Path) -> str:
    """Build and sign a SOAP 1.2 envelope with pugixml-compatible formatting via openssl CLI only."""
    ts_id = f'ts-qual-{uuid.uuid4().hex[:10]}'
    bst_id = f'bst-qual-{uuid.uuid4().hex[:10]}'
    now = datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    ts_xml = f'<wsu:Timestamp wsu:Id="{ts_id}"><wsu:Created>{now}</wsu:Created></wsu:Timestamp>'

    body_digest = base64.b64encode(hashlib.sha256(body_xml.encode('utf-8')).digest()).decode('ascii')
    ts_digest = base64.b64encode(hashlib.sha256(ts_xml.encode('utf-8')).digest()).decode('ascii')
    signed_info = (
        f'<ds:SignedInfo>'
        f'<ds:CanonicalizationMethod Algorithm="{C14N_URI}"/>'
        f'<ds:SignatureMethod Algorithm="http://www.w3.org/2001/04/xmldsig-more#rsa-sha256"/>'
        f'<ds:Reference URI="#{body_id}"><ds:Transforms><ds:Transform Algorithm="{C14N_URI}"/></ds:Transforms>'
        f'<ds:DigestMethod Algorithm="http://www.w3.org/2001/04/xmlenc#sha256"/><ds:DigestValue>{body_digest}</ds:DigestValue></ds:Reference>'
        f'<ds:Reference URI="#{ts_id}"><ds:Transforms><ds:Transform Algorithm="{C14N_URI}"/></ds:Transforms>'
        f'<ds:DigestMethod Algorithm="http://www.w3.org/2001/04/xmlenc#sha256"/><ds:DigestValue>{ts_digest}</ds:DigestValue></ds:Reference>'
        f'</ds:SignedInfo>'
    )
    sig_proc = subprocess.run(
        ['openssl', 'dgst', '-sha256', '-sign', str(key_pem)],
        input=signed_info.encode('utf-8'),
        capture_output=True,
        check=True,
    )
    sig_b64 = base64.b64encode(sig_proc.stdout).decode('ascii')
    cert_b64 = ''.join(
        line.strip() for line in cert_pem.read_text(encoding='utf-8').splitlines()
        if line.strip() and not line.strip().startswith('-----')
    )
    return (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<soap:Envelope xmlns:soap="http://www.w3.org/2003/05/soap-envelope" '
        'xmlns:wsa="http://www.w3.org/2005/08/addressing" '
        'xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
        'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd" '
        f'{extra_ns}>'
        '<soap:Header>'
        f'<wsa:Action soap:mustUnderstand="true">{action}</wsa:Action>'
        f'<wsa:MessageID>urn:uuid:{uuid.uuid4()}</wsa:MessageID>'
        '<wsse:Security soap:mustUnderstand="true">'
        f'{ts_xml}'
        f'<wsse:BinarySecurityToken wsu:Id="{bst_id}" '
        'EncodingType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary" '
        'ValueType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-x509-token-profile-1.0#X509v3">'
        f'{cert_b64}</wsse:BinarySecurityToken>'
        '<ds:Signature xmlns:ds="http://www.w3.org/2000/09/xmldsig#">'
        f'{signed_info}<ds:SignatureValue>{sig_b64}</ds:SignatureValue>'
        f'<ds:KeyInfo><wsse:SecurityTokenReference><wsse:Reference URI="#{bst_id}" '
        'ValueType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-x509-token-profile-1.0#X509v3"/>'
        '</wsse:SecurityTokenReference></ds:KeyInfo></ds:Signature>'
        '</wsse:Security></soap:Header>'
        f'{body_xml}</soap:Envelope>'
    )


class IheXdsProbe(Validation):
    def __init__(self, args):
        super().__init__(args)
        self.work = self.output / 'work'
        self.fixtures_dir = self.work / 'fixtures'
        self.fixtures_dir.mkdir(parents=True, exist_ok=True)
        self.external_mode = bool(args.xds_host and args.xds_port and args.atna_host and args.atna_port)
        self.certs_dir = Path(args.certs_dir) if args.certs_dir else (self.private / 'certs')
        self.peer_state = Path(args.peer_state) if args.peer_state else (self.output / 'peer-state')
        self.xds_state = self.peer_state / 'xds'
        self.atna_state = self.peer_state / 'atna'
        self.repo_uid = args.repo_uid
        self.source_oid = args.source_oid
        self.xds_host = args.xds_host or '127.0.0.1'
        self.atna_host = args.atna_host or '127.0.0.1'
        self.xds_port = args.xds_port or 0
        self.atna_port = args.atna_port or 0
        self.fixture_paths = []
        self.manifest_path = self.output / 'network-manifest.json'
        self.outcomes = {}
        self.atna_events_baseline = 0
        self.atna_errors_baseline = 0
        self._peer_procs = []
        self._peer_logs = []

    def setup_fixtures(self):
        for tool in ('openssl', 'curl'):
            require(shutil.which(tool), f'Missing required independent tool: {tool}')
        network_bin = self.bin / 'pacs_ihe_network_tests'
        require(network_bin.is_file(), f'Missing binary {network_bin}')

        study_uid = f'{self.run_uid}.1325.1'
        series_uid = f'{study_uid}.1'
        for idx in range(1, 4):
            ds = Dataset()
            ds.file_meta = FileMetaDataset()
            ds.file_meta.MediaStorageSOPClassUID = CT_IMAGE
            ds.file_meta.MediaStorageSOPInstanceUID = f'{series_uid}.{idx}'
            ds.file_meta.TransferSyntaxUID = EXPLICIT_LE
            ds.SOPClassUID = CT_IMAGE
            ds.SOPInstanceUID = ds.file_meta.MediaStorageSOPInstanceUID
            ds.StudyInstanceUID = study_uid
            ds.SeriesInstanceUID = series_uid
            ds.PatientName = 'IHE^NETWORK^TEST'
            ds.PatientID = f'IHE-SRC-{self.run_uid[-8:]}'
            ds.PatientBirthDate = '19750315'
            ds.PatientSex = 'F'
            ds.StudyDate = '20260510'
            ds.StudyTime = '120000'
            ds.StudyID = 'IHE1325'
            ds.AccessionNumber = f'ACC{idx}'
            ds.ReferringPhysicianName = '^Physician^Ordering'
            ds.Modality = 'CT'
            ds.SeriesNumber = '1'
            ds.InstanceNumber = str(idx)
            ds.Rows = 2
            ds.Columns = 2
            ds.SamplesPerPixel = 1
            ds.PhotometricInterpretation = 'MONOCHROME2'
            ds.BitsAllocated = 16
            ds.BitsStored = 12
            ds.HighBit = 11
            ds.PixelRepresentation = 0
            ds.PixelData = bytes([idx, 0, idx + 1, 0, idx + 2, 0, idx + 3, 0])
            ds.is_little_endian = True
            ds.is_implicit_VR = False
            path = self.fixtures_dir / f'ct-{idx}.dcm'
            ds.save_as(path, write_like_original=False)
            self.fixture_paths.append(path)

        if not self.external_mode:
            self.command(['bash', GEN_CERTS, self.certs_dir], timeout=30)
            require((self.certs_dir / 'ca.crt').is_file(), 'Certificate generation failed: missing ca.crt')
            self.xds_state.mkdir(parents=True, exist_ok=True)
            self.atna_state.mkdir(parents=True, exist_ok=True)
            xds_ready = self.work / 'xds.ready'
            atna_ready = self.work / 'atna.ready'

            xds_log = (self.output / 'xds-peer.log').open('w', encoding='utf-8')
            self._peer_logs.append(xds_log)
            curl_ver = subprocess.run(['curl', '--version'], capture_output=True, text=True, check=False).stdout
            tls_max_args = ['--tls-max', '1.2'] if 'LibreSSL/3.' in curl_ver else []
            xds_proc = subprocess.Popen(
                [
                    sys.executable, str(XDS_PEER),
                    '--host', self.xds_host, '--port', '0',
                    '--ca', str(self.certs_dir / 'ca.crt'),
                    '--cert', str(self.certs_dir / 'xds-server.crt'),
                    '--key', str(self.certs_dir / 'xds-server.key'),
                    '--sign-cert', str(self.certs_dir / 'peer-signer.crt'),
                    '--sign-key', str(self.certs_dir / 'peer-signer.key'),
                    '--state-dir', str(self.xds_state),
                    '--repo-uid', self.repo_uid,
                    '--ready-file', str(xds_ready),
                    *tls_max_args,
                ],
                stdout=xds_log, stderr=subprocess.STDOUT, start_new_session=True,
            )
            self._peer_procs.append(xds_proc)

            atna_log = (self.output / 'atna-peer.log').open('w', encoding='utf-8')
            self._peer_logs.append(atna_log)
            atna_proc = subprocess.Popen(
                [
                    sys.executable, str(ATNA_PEER),
                    '--host', self.atna_host, '--port', '0',
                    '--ca', str(self.certs_dir / 'ca.crt'),
                    '--cert', str(self.certs_dir / 'atna-server.crt'),
                    '--key', str(self.certs_dir / 'atna-server.key'),
                    '--state-dir', str(self.atna_state),
                    '--private-dir', str(self.private / 'atna-raw'),
                    '--ready-file', str(atna_ready),
                ],
                stdout=atna_log, stderr=subprocess.STDOUT, start_new_session=True,
            )
            self._peer_procs.append(atna_proc)

            self.xds_port = int(wait_for_file(xds_ready, xds_proc))
            self.atna_port = int(wait_for_file(atna_ready, atna_proc))

        return f'3 CT fixtures generated; peers xds={self.xds_host}:{self.xds_port} atna={self.atna_host}:{self.atna_port}'

    def stop_peers(self):
        for proc in self._peer_procs:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
        for proc in self._peer_procs:
            if proc.poll() is None:
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
        self._peer_procs.clear()
        for fh in self._peer_logs:
            fh.close()
        self._peer_logs.clear()

    def qualify_xds_peer(self):
        base = f'https://{self.xds_host}:{self.xds_port}'
        ca = self.certs_dir / 'ca.crt'
        cli_cert = self.certs_dir / 'client.crt'
        cli_key = self.certs_dir / 'client.key'
        sign_cert = self.certs_dir / 'signer.crt'
        sign_key = self.certs_dir / 'signer.key'

        health_raw = self.command([
            'curl', '--silent', '--show-error', '--fail',
            '--cacert', ca, '--cert', cli_cert, '--key', cli_key,
            f'{base}/health',
        ])
        health = json.loads(health_raw)
        require(health.get('status') == 'ok', f'Unexpected /health payload: {health}')

        # Negative mTLS qualification: untrusted client cert must be rejected by curl.
        self.command([
            'curl', '--silent', '--show-error', '--fail',
            '--cacert', ca,
            '--cert', self.certs_dir / 'untrusted-client.crt',
            '--key', self.certs_dir / 'untrusted-client.key',
            f'{base}/health',
        ], allowed=tuple(range(1, 256)))

        qual_payload = b'DICM-PEER-QUAL-' + os.urandom(32)
        qual_uid = f'1.2.826.0.1.3680043.10.543.9999.{uuid.uuid4().hex[:8]}'
        qual_entry = f'urn:uuid:{uuid.uuid4()}'
        qual_ss_uid = f'{qual_uid}.1'
        qual_ss_entry = f'urn:uuid:{uuid.uuid4()}'
        qual_pat = f'QUAL-{uuid.uuid4().hex[:8]}^^^&2.16.840.1.113883.3.99999.1&ISO'
        qual_pat_xml = qual_pat.replace('&', '&amp;')
        qual_cid = f'qual-{uuid.uuid4().hex[:8]}@peer-qual.local'

        iti41_body = (
            '<soap:Body wsu:Id="body-qual-41">'
            '<lcm:SubmitObjectsRequest><rim:RegistryObjectList>'
            f'<rim:ExtrinsicObject id="{qual_entry}" mimeType="application/dicom" objectType="urn:uuid:7edca82f-054d-47f2-a032-9b2a5b5186c1">'
            f'<xop:Include href="cid:{qual_cid}"/>'
            '<rim:Slot name="creationTime"><rim:ValueList><rim:Value>20260510120000</rim:Value></rim:ValueList></rim:Slot>'
            f'<rim:ExternalIdentifier identificationScheme="urn:uuid:2e82c1f6-a085-4c72-9da3-8640a32e42ab" registryObject="{qual_entry}" value="{qual_uid}" id="eid-qual-1" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:ExternalIdentifier"><rim:Name><rim:LocalizedString value="XDSDocumentEntry.uniqueId"/></rim:Name></rim:ExternalIdentifier>'
            f'<rim:ExternalIdentifier identificationScheme="urn:uuid:58a6f841-87b3-4a3e-92fd-a8ffeff98427" registryObject="{qual_entry}" value="{qual_pat_xml}" id="eid-qual-2" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:ExternalIdentifier"><rim:Name><rim:LocalizedString value="XDSDocumentEntry.patientId"/></rim:Name></rim:ExternalIdentifier>'
            '</rim:ExtrinsicObject>'
            f'<rim:RegistryPackage id="{qual_ss_entry}" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:RegistryPackage">'
            f'<rim:ExternalIdentifier identificationScheme="urn:uuid:96fdda7c-d067-4183-912e-bf5ee74998a8" registryObject="{qual_ss_entry}" value="{qual_ss_uid}" id="eid-qual-3" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:ExternalIdentifier"><rim:Name><rim:LocalizedString value="XDSSubmissionSet.uniqueId"/></rim:Name></rim:ExternalIdentifier>'
            f'<rim:ExternalIdentifier identificationScheme="urn:uuid:554ac39e-e3fe-47fe-b233-965d2a147832" registryObject="{qual_ss_entry}" value="{self.source_oid}" id="eid-qual-4" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:ExternalIdentifier"><rim:Name><rim:LocalizedString value="XDSSubmissionSet.sourceId"/></rim:Name></rim:ExternalIdentifier>'
            f'<rim:ExternalIdentifier identificationScheme="urn:uuid:6b5aea1a-874d-4603-a4bc-96a0a7b38446" registryObject="{qual_ss_entry}" value="{qual_pat_xml}" id="eid-qual-5" objectType="urn:oasis:names:tc:ebxml-regrep:ObjectType:RegistryObject:ExternalIdentifier"><rim:Name><rim:LocalizedString value="XDSSubmissionSet.patientId"/></rim:Name></rim:ExternalIdentifier>'
            '</rim:RegistryPackage>'
            '</rim:RegistryObjectList></lcm:SubmitObjectsRequest></soap:Body>'
        )
        iti41_env = build_independent_signed_xml(
            'urn:ihe:iti:2007:RegisterDocumentSet-b',
            'body-qual-41',
            iti41_body,
            'xmlns:lcm="urn:oasis:names:tc:ebxml-regrep:xsd:lcm:3.0" xmlns:rim="urn:oasis:names:tc:ebxml-regrep:xsd:rim:3.0" xmlns:xop="http://www.w3.org/2004/08/xop/include"',
            sign_cert,
            sign_key,
        )
        boundary = f'----=_Part_qual_{uuid.uuid4().hex[:12]}'
        mtom_req = self.work / 'qual-iti41.mtom'
        mtom_req.write_bytes(
            f'--{boundary}\r\nContent-Type: application/xop+xml; charset=UTF-8; type="application/soap+xml"\r\n'
            f'Content-Transfer-Encoding: 8bit\r\nContent-ID: <root@qual>\r\n\r\n{iti41_env}\r\n'
            f'--{boundary}\r\nContent-Type: application/dicom\r\nContent-Transfer-Encoding: binary\r\n'
            f'Content-ID: <{qual_cid}>\r\n\r\n'.encode('utf-8') + qual_payload + f'\r\n--{boundary}--\r\n'.encode('ascii')
        )
        submit_resp = self.command([
            'curl', '--silent', '--show-error', '--fail',
            '--cacert', ca, '--cert', cli_cert, '--key', cli_key,
            '-H', f'Content-Type: multipart/related; boundary="{boundary}"; type="application/xop+xml"; start="<root@qual>"',
            '--data-binary', f'@{mtom_req}',
            f'{base}/iti41',
        ])
        require(STATUS_SUCCESS in submit_resp, f'Peer qualification ITI-41 failed: {submit_resp}')

        iti18_body = (
            '<soap:Body wsu:Id="body-qual-18">'
            '<query:AdhocQueryRequest><query:ResponseOption returnComposedObjects="true" returnType="LeafClass"/>'
            '<rim:AdhocQuery id="urn:uuid:14d4debf-8f97-4251-9a1e-a3a9d68b2a6f">'
            f'<rim:Slot name="$XDSDocumentEntryPatientId"><rim:ValueList><rim:Value>(\'{qual_pat_xml}\')</rim:Value></rim:ValueList></rim:Slot>'
            '</rim:AdhocQuery></query:AdhocQueryRequest></soap:Body>'
        )
        iti18_env = build_independent_signed_xml(
            'urn:ihe:iti:2007:RegistryStoredQuery',
            'body-qual-18',
            iti18_body,
            'xmlns:query="urn:oasis:names:tc:ebxml-regrep:xsd:query:3.0" xmlns:rim="urn:oasis:names:tc:ebxml-regrep:xsd:rim:3.0"',
            sign_cert,
            sign_key,
        )
        query_resp = self.command([
            'curl', '--silent', '--show-error', '--fail',
            '--cacert', ca, '--cert', cli_cert, '--key', cli_key,
            '-H', 'Content-Type: application/soap+xml; charset=UTF-8',
            '--data-binary', iti18_env,
            f'{base}/iti18',
        ])
        require(qual_uid in query_resp and hashlib.sha256(qual_payload).hexdigest() in query_resp,
                'Peer qualification ITI-18 did not return expected document/hash')

        iti43_body = (
            '<soap:Body wsu:Id="body-qual-43">'
            '<xdsb:RetrieveDocumentSetRequest><xdsb:DocumentRequest>'
            f'<xdsb:RepositoryUniqueId>{self.repo_uid}</xdsb:RepositoryUniqueId>'
            f'<xdsb:DocumentUniqueId>{qual_uid}</xdsb:DocumentUniqueId>'
            '</xdsb:DocumentRequest></xdsb:RetrieveDocumentSetRequest></soap:Body>'
        )
        iti43_env = build_independent_signed_xml(
            'urn:ihe:iti:2007:RetrieveDocumentSet',
            'body-qual-43',
            iti43_body,
            'xmlns:xdsb="urn:ihe:iti:xds-b:2007"',
            sign_cert,
            sign_key,
        )
        ret_raw = self.work / 'qual-iti43.raw'
        self.command([
            'curl', '--silent', '--show-error', '--fail',
            '--cacert', ca, '--cert', cli_cert, '--key', cli_key,
            '-H', 'Content-Type: application/soap+xml; charset=UTF-8',
            '--data-binary', iti43_env,
            '-o', ret_raw,
            f'{base}/iti43',
        ])
        require(qual_payload in ret_raw.read_bytes(), 'Peer qualification ITI-43 did not preserve binary bytes')
        return 'External XDS peer qualified with curl/openssl (mTLS, ITI-41/18/43, negative client cert)'

    def qualify_atna_peer(self):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_verify_locations(str(self.certs_dir / 'ca.crt'))
        ctx.load_cert_chain(str(self.certs_dir / 'client.crt'), str(self.certs_dir / 'client.key'))

        sent_digests = []
        now = datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%S.000Z')
        with socket.create_connection((self.atna_host, self.atna_port), timeout=5) as raw:
            with ctx.wrap_socket(raw, server_hostname=self.atna_host) as tls:
                for idx in (1, 2):
                    xml = (
                        f'<?xml version="1.0" encoding="UTF-8"?>\n<AuditMessage>\n'
                        f'  <EventIdentification EventActionCode="E" EventDateTime="{now}" EventOutcomeIndicator="0">\n'
                        f'    <EventID csd-code="110112" codeSystemName="DCM" originalText="Query"/>\n'
                        f'  </EventIdentification>\n'
                        f'  <ActiveParticipant UserID="QUAL_{idx}" UserIsRequestor="true"/>\n'
                        f'  <AuditSourceIdentification AuditSourceID="ATNA_PEER_QUAL"/>\n'
                        f'</AuditMessage>\n'
                    )
                    payload = (
                        f'<86>1 {now} peer-qual-host peer-qual - IHE+RFC-3881 - '.encode('ascii')
                        + b'\xef\xbb\xbf'
                        + xml.encode('utf-8')
                    )
                    sent_digests.append(hashlib.sha256(payload).hexdigest())
                    frame = f'{len(payload)} '.encode('ascii') + payload
                    tls.sendall(frame)
                try:
                    tls.unwrap()
                except ssl.SSLError:
                    pass

        # Negative mTLS qualification: untrusted client certificate must fail.
        bad_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        bad_ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        bad_ctx.load_verify_locations(str(self.certs_dir / 'ca.crt'))
        bad_ctx.load_cert_chain(str(self.certs_dir / 'untrusted-client.crt'), str(self.certs_dir / 'untrusted-client.key'))
        rejected = False
        try:
            with socket.create_connection((self.atna_host, self.atna_port), timeout=5) as raw:
                with bad_ctx.wrap_socket(raw, server_hostname=self.atna_host) as tls:
                    tls.sendall(b'1 x')
                    tls.recv(16)
        except (ssl.SSLError, OSError):
            rejected = True
        require(rejected, 'ATNA peer accepted untrusted client certificate')

        deadline = time.monotonic() + 5.0
        events = []
        while time.monotonic() < deadline:
            events = [row for row in load_jsonl(self.atna_state / 'audit-events.jsonl')
                      if row.get('audit_source_id') == 'ATNA_PEER_QUAL']
            if len(events) >= 2:
                break
            time.sleep(0.05)
        require([e['sha256'] for e in events[:2]] == sent_digests, 'ATNA peer did not record multi-frame RFC 5425 messages')
        self.atna_events_baseline = len(load_jsonl(self.atna_state / 'audit-events.jsonl'))
        self.atna_errors_baseline = len(load_jsonl(self.atna_state / 'errors.jsonl'))
        return 'External ATNA RFC 5425 TLS peer qualified (multi-frame stream + mTLS rejection)'

    def run_network_binary(self):
        report = self.output / 'ihe-network.xml'
        env = dict(
            os.environ,
            PACS_IHE_XDS_BASE_URL=f'https://{self.xds_host}:{self.xds_port}',
            PACS_IHE_ATNA_HOST=self.atna_host,
            PACS_IHE_ATNA_PORT=str(self.atna_port),
            PACS_IHE_REPO_UID=self.repo_uid,
            PACS_IHE_SOURCE_OID=self.source_oid,
            PACS_IHE_CERT_DIR=str(self.certs_dir),
            PACS_IHE_FIXTURE_FILES=';'.join(str(p) for p in self.fixture_paths),
            PACS_IHE_MANIFEST_OUT=str(self.manifest_path),
        )
        self.command(
            [self.bin / 'pacs_ihe_network_tests', '[ihe-network]', '--reporter', 'console', '--reporter', f'xml::out={report}'],
            timeout=300,
            env=env,
            allowed=tuple(range(0, 256)),
        )
        root = ET.parse(report).getroot()
        for case in root.iter('TestCase'):
            res = case.find('OverallResult')
            failures = [' '.join((node.text or '').split()) for node in case.iter('Expression') if node.get('success') == 'false']
            self.outcomes[case.get('name')] = dict(success=res is not None and res.get('success') == 'true', failures=failures)
        unknown = sorted(set(self.outcomes) - set(NET_CASES))
        missing = sorted(set(NET_CASES) - set(self.outcomes))
        require(not unknown and not missing, f'pacs_ihe_network_tests mismatch: missing={missing} unknown={unknown}')
        if not self.external_mode:
            self.stop_peers()
        return f'{len(self.outcomes)} live network Catch2 cases ran against external XDS + ATNA peers'

    def _catch2_ok(self, key: str) -> dict:
        name = next(k for k, v in NET_CASES.items() if v == key)
        outcome = self.outcomes[name]
        require(outcome['success'], f'Catch2 failed: {outcome["failures"][:3]}')
        manifest = json.loads(self.manifest_path.read_text(encoding='utf-8'))
        require(key in manifest['cases'], f'Manifest missing case key {key}')
        return manifest['cases'][key]

    def _db_docs_by_uid(self) -> dict:
        db = self.xds_state / 'registry.db'
        require(db.exists(), f'Missing peer SQLite registry: {db}')
        conn = sqlite3.connect(f'file:{db}?mode=ro', uri=True)
        conn.row_factory = sqlite3.Row
        try:
            rows = conn.execute('SELECT * FROM documents').fetchall()
            return {r['unique_id']: dict(r) for r in rows}
        finally:
            conn.close()

    def verify_kos_roundtrip(self):
        meta = self._catch2_ok('kos-roundtrip')
        docs = self._db_docs_by_uid()
        uid = meta['document_unique_ids'][0]
        row = docs.get(uid)
        require(row is not None, f'KOS document {uid} missing from registry.db')
        require(row['patient_id'] == meta['patient_id'], 'Registry patient_id mismatch')
        require(row['sha256'] == meta['sha256_digests'][0], 'Registry sha256 mismatch')
        blob = Path(row['blob_path'])
        require(blob.exists() and hashlib.sha256(blob.read_bytes()).hexdigest() == row['sha256'], 'Repository blob integrity mismatch')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        require(any(r.get('transaction') == 'ITI-41' and uid in r.get('document_unique_ids', []) for r in reqs), 'ITI-41 request missing')
        require(any(r.get('transaction') == 'ITI-43' and r.get('inline') is False and r.get('found') is True for r in reqs), 'MTOM ITI-43 missing')
        return f'KOS {uid} verified in registry.db + repository blob ({row["size_bytes"]} bytes)'

    def verify_multi_doc_filter(self):
        meta = self._catch2_ok('multi-doc-and-filter')
        docs = self._db_docs_by_uid()
        for uid, digest_val in zip(meta['document_unique_ids'], meta['sha256_digests']):
            row = docs.get(uid)
            require(row is not None and row['sha256'] == digest_val, f'Missing/corrupt multi-doc row {uid}')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        require(any(r.get('transaction') == 'ITI-43' and r.get('inline') is True and r.get('found') is True for r in reqs), 'Inline ITI-43 not logged')
        return f'2 documents stored and inline base64 ITI-43 verified'

    def verify_unknown_patient(self):
        self._catch2_ok('unknown-patient')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        require(any(r.get('transaction') == 'ITI-18' and r.get('result_count') == 0 for r in reqs), 'Zero-result ITI-18 not logged')
        return 'ITI-18 zero-result query verified on peer'

    def verify_missing_document(self):
        self._catch2_ok('missing-document')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        require(any(r.get('transaction') == 'ITI-43' and r.get('found') is False for r in reqs), 'Not-found ITI-43 not logged')
        return 'ITI-43 not-found signed response verified on peer'

    def verify_duplicate_conflict(self):
        meta = self._catch2_ok('duplicate-conflict')
        uid = meta['document_unique_ids'][0]
        row = self._db_docs_by_uid().get(uid)
        require(row is not None and row['sha256'] == meta['sha256_digests'][0], 'Duplicate submission overwrote original hash')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        require(any(r.get('transaction') == 'ITI-41' and uid in r.get('document_unique_ids', []) and r.get('conflict') == 'XDSNonIdenticalHash' for r in reqs),
                'XDSNonIdenticalHash rejection not logged')
        return 'Conflicting ITI-41 rejected with XDSNonIdenticalHash and original blob preserved'

    def verify_soap_fault(self):
        self._catch2_ok('soap-fault')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        paths = {r.get('path') for r in reqs if r.get('status') == 500}
        require({'/iti41-fault', '/iti18-fault'} <= paths, f'Expected HTTP 500 fault logs, got {paths}')
        return 'HTTP 500 SOAP Fault paths verified'

    def verify_sig_and_mtom(self):
        self._catch2_ok('signature-and-mtom-errors')
        reqs = load_jsonl(self.xds_state / 'requests.jsonl')
        txs = {r.get('transaction') for r in reqs}
        require({'ITI-43-TAMPERED', 'ITI-18-UNSIGNED', 'ITI-43-BAD-MTOM'} <= txs, f'Missing negative wire endpoints in logs: {txs}')
        return 'Tampered WS-Security signature, unsigned ITI-18, and malformed MTOM rejections verified'

    def verify_mtls_rejection(self):
        self._catch2_ok('mtls-rejection')
        tls_errs = load_jsonl(self.xds_state / 'tls-errors.jsonl')
        require(len(tls_errs) >= 1, 'XDS peer did not observe TLS handshake rejection')
        return f'Server logged {len(tls_errs)} mTLS rejection(s)'

    def verify_atna_correlation(self):
        manifest = json.loads(self.manifest_path.read_text(encoding='utf-8'))
        expected = [audit for case in manifest['cases'].values() for audit in case['expected_audits']]
        deadline = time.monotonic() + 5.0
        received = []
        while time.monotonic() < deadline:
            all_events = load_jsonl(self.atna_state / 'audit-events.jsonl')[self.atna_events_baseline:]
            received = [e for e in all_events if e.get('audit_source_id') == 'PACS_IHE_NET']
            if len(received) >= len(expected):
                break
            time.sleep(0.05)

        errors = load_jsonl(self.atna_state / 'errors.jsonl')[self.atna_errors_baseline:]
        require(not errors, f'ATNA peer recorded framing/TLS/XML errors during PACS run: {errors}')
        require(len(received) == len(expected), f'Expected {len(expected)} ATNA events, received {len(received)}')

        cert_lines = [
            line.strip()
            for line in (self.certs_dir / 'client.crt').read_text(encoding='utf-8').splitlines()
            if line.strip() and not line.strip().startswith('-----')
        ]
        expected_client_sha = hashlib.sha256(base64.b64decode(''.join(cert_lines))).hexdigest()
        for ev in received:
            require(bool(ev.get('tls_version')), f'ATNA event missing TLS version metadata: {ev}')
            require(ev.get('client_cert_sha256') == expected_client_sha,
                    f'ATNA event client cert mismatch: {ev.get("client_cert_sha256")}')

        remaining = list(received)
        for want in expected:
            eid_code, action, etype = AUDIT_MAP[want['transaction']]
            matched_idx = None
            for idx, ev in enumerate(remaining):
                if (ev.get('event_id_code') == eid_code and ev.get('event_action') == action
                        and ev.get('event_outcome') == want['outcome'] and etype in ev.get('event_type_codes', [])):
                    obj_ids = {o.get('object_id') for o in ev.get('objects', [])}
                    if want['patient_id'] and want['patient_id'] not in obj_ids:
                        continue
                    if want['object_id'] and want['object_id'] not in obj_ids:
                        continue
                    matched_idx = idx
                    break
            require(matched_idx is not None, f'No external ATNA audit event matched {want}')
            remaining.pop(matched_idx)
        return f'{len(received)} external RFC 5425 TLS syslog / RFC 3881 events matched all XDS.b transactions'

    def run_all(self):
        self.case('ihe.setup', self.setup_fixtures, phase='fixture_preparation')
        self.case('ihe.peer.xds-mtls', self.qualify_xds_peer, requires=['ihe.setup'], phase='peer_preparation')
        self.case('ihe.peer.atna-tls', self.qualify_atna_peer, requires=['ihe.setup'], phase='peer_preparation')
        self.case('ihe.network.run', self.run_network_binary, requires=['ihe.peer.xds-mtls', 'ihe.peer.atna-tls'], phase='prerequisite')

        req = ['ihe.network.run']
        self.case('ihe.network.kos-roundtrip', self.verify_kos_roundtrip, requires=req)
        self.case('ihe.network.multi-doc-and-filter', self.verify_multi_doc_filter, requires=req)
        self.case('ihe.network.unknown-patient', self.verify_unknown_patient, requires=req)
        self.case('ihe.network.missing-document', self.verify_missing_document, requires=req)
        self.case('ihe.network.duplicate-conflict', self.verify_duplicate_conflict, requires=req)
        self.case('ihe.network.soap-fault', self.verify_soap_fault, requires=req)
        self.case('ihe.network.signature-and-mtom-errors', self.verify_sig_and_mtom, requires=req)
        self.case('ihe.network.mtls-rejection', self.verify_mtls_rejection, requires=req)
        self.case('ihe.network.atna-audit-correlation', self.verify_atna_correlation, requires=req)

        counts = {s: sum(1 for row in self.results if row['status'] == s) for s in ('passed', 'failed', 'blocked')}
        (self.output / 'ihe-xds-summary.json').write_text(
            json.dumps(
                dict(
                    counts=counts,
                    xds_endpoint=f'https://{self.xds_host}:{self.xds_port}',
                    atna_endpoint=f'{self.atna_host}:{self.atna_port}',
                    failures=[dict(id=r['id'], detail=r['detail']) for r in self.results if r['status'] == 'failed'],
                    blocked=[dict(id=r['id'], detail=r['detail']) for r in self.results if r['status'] == 'blocked'],
                ),
                indent=2,
            ) + '\n',
            encoding='utf-8',
        )
        print(json.dumps(counts), flush=True)
        return int(counts['failed'] > 0 or counts['blocked'] > 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True)
    parser.add_argument('--build-dir', default='/workspace/build')
    parser.add_argument('--source-revision', required=True)
    parser.add_argument('--source-digest', required=True)
    parser.add_argument('--xds-host', default='')
    parser.add_argument('--xds-port', type=int, default=0)
    parser.add_argument('--atna-host', default='')
    parser.add_argument('--atna-port', type=int, default=0)
    parser.add_argument('--certs-dir', default='')
    parser.add_argument('--peer-state', default='')
    parser.add_argument('--repo-uid', default='1.2.826.0.1.3680043.10.543.1325.2')
    parser.add_argument('--source-oid', default='1.2.826.0.1.3680043.10.543.1325.1')
    args = parser.parse_args()
    args.profile = 'uncompressed'
    probe = IheXdsProbe(args)
    try:
        return probe.run_all()
    finally:
        probe.stop_peers()
        for path in probe.private.rglob('*'):
            if path.is_file() and (path.suffix == '.key' or path.name.endswith('-key.pem')):
                path.unlink()


if __name__ == '__main__':
    raise SystemExit(main())
