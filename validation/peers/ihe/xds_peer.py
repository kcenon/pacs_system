#!/usr/bin/env python3
"""Independent HTTPS/mTLS IHE XDS.b Registry & Repository peer (#1325).

Implements ITI-41 (Provide and Register Document Set-b with MTOM),
ITI-18 (Registry Stored Query FindDocuments/GetDocuments), and ITI-43
(Retrieve Document Set with MTOM and inline base64 modes), backed by SQLite
and on-disk binary storage, using only the Python standard library and the
`openssl` CLI. Shares no PACS code.
"""
import argparse
import base64
from datetime import datetime, timezone
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import signal
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import threading
from urllib.parse import parse_qs, urlparse
import uuid
import xml.etree.ElementTree as ET

SOAP_ENV = 'http://www.w3.org/2003/05/soap-envelope'
WSA = 'http://www.w3.org/2005/08/addressing'
WSSE = 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd'
WSU = 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd'
RS = 'urn:oasis:names:tc:ebxml-regrep:xsd:rs:3.0'
LCM = 'urn:oasis:names:tc:ebxml-regrep:xsd:lcm:3.0'
RIM = 'urn:oasis:names:tc:ebxml-regrep:xsd:rim:3.0'
QUERY = 'urn:oasis:names:tc:ebxml-regrep:xsd:query:3.0'
XDSB = 'urn:ihe:iti:xds-b:2007'
XOP = 'http://www.w3.org/2004/08/xop/include'
DS = 'http://www.w3.org/2000/09/xmldsig#'

STATUS_SUCCESS = 'urn:oasis:names:tc:ebxml-regrep:ResponseStatusType:Success'
STATUS_FAILURE = 'urn:oasis:names:tc:ebxml-regrep:ResponseStatusType:Failure'
STATUS_APPROVED = 'urn:oasis:names:tc:ebxml-regrep:StatusType:Approved'

FIND_DOCUMENTS_ID = 'urn:uuid:14d4debf-8f97-4251-9a1e-a3a9d68b2a6f'
GET_DOCUMENTS_ID = 'urn:uuid:5737b14c-8a1a-4539-b659-e03a34a5e1e4'

SS_UNIQUE_ID = 'urn:uuid:96fdda7c-d067-4183-912e-bf5ee74998a8'
SS_SOURCE_ID = 'urn:uuid:554ac39e-e3fe-47fe-b233-965d2a147832'
SS_PATIENT_ID = 'urn:uuid:6b5aea1a-874d-4603-a4bc-96a0a7b38446'

DOC_UNIQUE_ID = 'urn:uuid:2e82c1f6-a085-4c72-9da3-8640a32e42ab'
DOC_PATIENT_ID = 'urn:uuid:58a6f841-87b3-4a3e-92fd-a8ffeff98427'
DOC_CLASS_CODE = 'urn:uuid:41a5887f-8865-4c09-adf7-e362475b143a'
DOC_FORMAT_CODE = 'urn:uuid:a09d5840-386c-46f2-b5ad-9c3699a4309d'
DOC_TYPE_CODE = 'urn:uuid:f0306f51-975f-434e-a61b-a3f66f70e3dc'

XML_ENC_SHA256 = 'http://www.w3.org/2001/04/xmlenc#sha256'
XML_DSIG_RSA_SHA256 = 'http://www.w3.org/2001/04/xmldsig-more#rsa-sha256'
DEFAULT_C14N_URI = 'urn:kcenon:xds:c14n:pugixml-format-raw-v1'


def esc_text(val: str) -> str:
    return val.replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;')


def esc_attr(val: str) -> str:
    return (
        val.replace('&', '&amp;')
        .replace('<', '&lt;')
        .replace('>', '&gt;')
        .replace('"', '&quot;')
    )


class RawXmlNode:
    """Deterministic UTF-8 raw XML serializer matching pugixml format_raw."""

    def __init__(self, tag, attrs=None, text=None):
        self.tag = tag
        self.attrs = list(attrs or [])
        self.text = text
        self.children = []

    def add(self, child):
        self.children.append(child)
        return child

    def child(self, tag, attrs=None, text=None):
        return self.add(RawXmlNode(tag, attrs=attrs, text=text))

    def render(self) -> str:
        attr_str = ''.join(f' {k}="{esc_attr(str(v))}"' for k, v in self.attrs)
        if not self.children and not self.text:
            return f'<{self.tag}{attr_str}/>'
        if not self.children:
            return f'<{self.tag}{attr_str}>{esc_text(self.text)}</{self.tag}>'
        inner = ''.join(c.render() for c in self.children)
        return f'<{self.tag}{attr_str}>{inner}</{self.tag}>'


def utc_iso() -> str:
    return datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def local_name(tag: str) -> str:
    return tag.rsplit('}', 1)[-1] if '}' in tag else tag


def extract_element_substring(xml_text: str, start_idx: int) -> str:
    """Slice one balanced XML element starting at '<tag ...'."""
    i = start_idx
    n = len(xml_text)
    depth = 0
    while i < n:
        lt = xml_text.find('<', i)
        if lt < 0:
            break
        if xml_text.startswith('<!--', lt):
            end_c = xml_text.find('-->', lt + 4)
            if end_c < 0:
                break
            i = end_c + 3
            continue
        if xml_text.startswith('<?', lt):
            end_p = xml_text.find('?>', lt + 2)
            if end_p < 0:
                break
            i = end_p + 2
            continue
        is_close = lt + 1 < n and xml_text[lt + 1] == '/'
        quote = None
        j = lt + 1
        while j < n:
            ch = xml_text[j]
            if quote is not None:
                if ch == quote:
                    quote = None
            elif ch in ('"', "'"):
                quote = ch
            elif ch == '>':
                break
            j += 1
        if j >= n:
            break
        self_close = j > lt + 1 and xml_text[j - 1] == '/'
        if is_close:
            depth -= 1
        elif not self_close:
            depth += 1
        i = j + 1
        if depth == 0:
            return xml_text[start_idx:i]
    raise ValueError('Unterminated XML element in wire payload')


def find_raw_element_by_tag(xml_text: str, tag_name: str) -> str:
    pattern = re.compile(rf'<{re.escape(tag_name)}(?:[\s/>])')
    match = pattern.search(xml_text)
    if not match:
        raise ValueError(f'Element <{tag_name}> not found in XML')
    return extract_element_substring(xml_text, match.start())


def find_raw_element_by_wsu_id(xml_text: str, target_id: str) -> str:
    pattern = re.compile(rf'<([A-Za-z0-9_:-]+)\b[^>]*\bwsu:Id="{re.escape(target_id)}"[^>]*>')
    match = pattern.search(xml_text)
    if not match:
        raise ValueError(f'Element with wsu:Id="{target_id}" not found in XML')
    return extract_element_substring(xml_text, match.start())


def verify_wss_signature(xml_text: str, expected_c14n_uri: str):
    """Verify ds:Signature in wsse:Security against raw XML substrings via OpenSSL."""
    root = ET.fromstring(xml_text)
    bst = None
    sig = None
    for elem in root.iter():
        ln = local_name(elem.tag)
        if ln == 'BinarySecurityToken' and bst is None:
            bst = elem
        elif ln == 'Signature' and sig is None:
            sig = elem
    if bst is None or sig is None:
        raise ValueError('Missing BinarySecurityToken or ds:Signature')

    signed_info = None
    sig_val_el = None
    for child in sig:
        if local_name(child.tag) == 'SignedInfo':
            signed_info = child
        elif local_name(child.tag) == 'SignatureValue':
            sig_val_el = child
    if signed_info is None or sig_val_el is None:
        raise ValueError('Signature missing SignedInfo or SignatureValue')

    c14n_el = next((c for c in signed_info if local_name(c.tag) == 'CanonicalizationMethod'), None)
    if c14n_el is None or c14n_el.attrib.get('Algorithm') != expected_c14n_uri:
        raise ValueError('Unsupported CanonicalizationMethod Algorithm')

    refs = [c for c in signed_info if local_name(c.tag) == 'Reference']
    if not refs:
        raise ValueError('SignedInfo contains zero ds:Reference entries')
    for ref in refs:
        uri = ref.attrib.get('URI', '')
        if not uri.startswith('#') or len(uri) < 2:
            raise ValueError(f'Invalid ds:Reference URI: {uri!r}')
        target_id = uri[1:]
        digest_val_el = next((c for c in ref if local_name(c.tag) == 'DigestValue'), None)
        if digest_val_el is None:
            raise ValueError(f'Reference #{target_id} missing DigestValue')
        raw_target = find_raw_element_by_wsu_id(xml_text, target_id)
        got_digest = base64.b64encode(hashlib.sha256(raw_target.encode('utf-8')).digest()).decode('ascii')
        want_digest = ''.join((digest_val_el.text or '').split())
        if got_digest != want_digest:
            raise ValueError(f'Digest mismatch for #{target_id}')

    raw_signed_info = find_raw_element_by_tag(xml_text, 'ds:SignedInfo').encode('utf-8')
    cert_der = base64.b64decode(''.join((bst.text or '').split()))
    sig_bytes = base64.b64decode(''.join((sig_val_el.text or '').split()))

    with tempfile.TemporaryDirectory(prefix='xds-verify-') as tmp:
        tmp_path = Path(tmp)
        cert_file = tmp_path / 'cert.der'
        pub_file = tmp_path / 'pub.pem'
        si_file = tmp_path / 'signed_info.bin'
        sig_file = tmp_path / 'sig.bin'
        cert_file.write_bytes(cert_der)
        si_file.write_bytes(raw_signed_info)
        sig_file.write_bytes(sig_bytes)

        pub_res = subprocess.run(
            ['openssl', 'x509', '-inform', 'DER', '-in', str(cert_file), '-pubkey', '-noout'],
            capture_output=True,
            check=False,
        )
        if pub_res.returncode != 0:
            raise ValueError(f'openssl x509 pubkey failed: {pub_res.stderr.decode(errors="replace")}')
        pub_file.write_bytes(pub_res.stdout)

        ver_res = subprocess.run(
            ['openssl', 'dgst', '-sha256', '-verify', str(pub_file), '-signature', str(sig_file), str(si_file)],
            capture_output=True,
            check=False,
        )
        if ver_res.returncode != 0:
            raise ValueError(f'openssl signature verify failed: {ver_res.stderr.decode(errors="replace")}')


def sign_raw_envelope(
    action_uri: str,
    body_id: str,
    body_node: RawXmlNode,
    extra_ns: list,
    cert_der: bytes,
    key_path: Path,
    c14n_uri: str,
) -> str:
    """Build and WS-Security sign a SOAP 1.2 envelope serialized with pugixml format_raw rules."""
    uid_hex = uuid.uuid4().hex
    ts_id = f'ts-peer-{uid_hex[:12]}'
    bst_id = f'bst-peer-{uid_hex[:12]}'

    ts_node = RawXmlNode('wsu:Timestamp', [('wsu:Id', ts_id)])
    ts_node.child('wsu:Created', text=utc_iso())

    body_bytes = body_node.render().encode('utf-8')
    ts_bytes = ts_node.render().encode('utf-8')
    body_digest = base64.b64encode(hashlib.sha256(body_bytes).digest()).decode('ascii')
    ts_digest = base64.b64encode(hashlib.sha256(ts_bytes).digest()).decode('ascii')

    signed_info = RawXmlNode('ds:SignedInfo')
    signed_info.child('ds:CanonicalizationMethod', [('Algorithm', c14n_uri)])
    signed_info.child('ds:SignatureMethod', [('Algorithm', XML_DSIG_RSA_SHA256)])
    for ref_id, digest_b64 in ((body_id, body_digest), (ts_id, ts_digest)):
        ref = signed_info.child('ds:Reference', [('URI', f'#{ref_id}')])
        xforms = ref.child('ds:Transforms')
        xforms.child('ds:Transform', [('Algorithm', c14n_uri)])
        ref.child('ds:DigestMethod', [('Algorithm', XML_ENC_SHA256)])
        ref.child('ds:DigestValue', text=digest_b64)

    signed_info_bytes = signed_info.render().encode('utf-8')
    sig_proc = subprocess.run(
        ['openssl', 'dgst', '-sha256', '-sign', str(key_path)],
        input=signed_info_bytes,
        capture_output=True,
        check=False,
    )
    if sig_proc.returncode != 0:
        raise RuntimeError(f'openssl dgst -sign failed: {sig_proc.stderr.decode(errors="replace")}')
    sig_b64 = base64.b64encode(sig_proc.stdout).decode('ascii')
    cert_b64 = base64.b64encode(cert_der).decode('ascii')

    env_attrs = [
        ('xmlns:soap', SOAP_ENV),
        ('xmlns:wsa', WSA),
        ('xmlns:wsse', WSSE),
        ('xmlns:wsu', WSU),
    ] + list(extra_ns)
    env = RawXmlNode('soap:Envelope', env_attrs)
    header = env.child('soap:Header')
    header.child('wsa:Action', [('soap:mustUnderstand', 'true')], text=action_uri)
    header.child('wsa:MessageID', text=f'urn:uuid:{uuid.uuid4()}')
    sec = header.child('wsse:Security', [('soap:mustUnderstand', 'true')])
    sec.add(ts_node)
    sec.child(
        'wsse:BinarySecurityToken',
        [
            ('wsu:Id', bst_id),
            ('EncodingType', 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary'),
            ('ValueType', 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-x509-token-profile-1.0#X509v3'),
        ],
        text=cert_b64,
    )
    sig_node = sec.child('ds:Signature', [('xmlns:ds', DS)])
    sig_node.add(signed_info)
    sig_node.child('ds:SignatureValue', text=sig_b64)
    ki = sig_node.child('ds:KeyInfo')
    str_node = ki.child('wsse:SecurityTokenReference')
    str_node.child(
        'wsse:Reference',
        [
            ('URI', f'#{bst_id}'),
            ('ValueType', 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-x509-token-profile-1.0#X509v3'),
        ],
    )
    env.add(body_node)
    return '<?xml version="1.0" encoding="UTF-8"?>' + env.render()


def extract_boundary(content_type: str) -> str:
    match = re.search(r'boundary=(?:"([^"]+)"|([^;\s]+))', content_type, re.IGNORECASE)
    if not match:
        return ''
    return match.group(1) or match.group(2) or ''


def parse_multipart_related(content_type: str, body: bytes):
    """Strictly parse multipart/related MTOM payload into (root_xml, parts_by_cid)."""
    boundary = extract_boundary(content_type)
    if not boundary:
        raise ValueError('Missing multipart boundary in Content-Type')
    delim = ('--' + boundary).encode('ascii')
    close_delim = delim + b'--'
    first = body.find(delim)
    if first < 0:
        raise ValueError('Multipart body missing opening boundary')

    parts = []
    cursor = first
    while cursor < len(body):
        if body.startswith(close_delim, cursor):
            break
        if not body.startswith(delim, cursor):
            raise ValueError('Malformed multipart boundary alignment')
        after = cursor + len(delim)
        if body[after:after + 2] != b'\r\n':
            raise ValueError('Multipart boundary missing trailing CRLF')
        part_start = after + 2
        next_pos = body.find(b'\r\n' + delim, part_start)
        if next_pos < 0:
            raise ValueError('Unterminated multipart section')
        raw_part = body[part_start:next_pos]
        hdr_end = raw_part.find(b'\r\n\r\n')
        if hdr_end < 0:
            raise ValueError('Multipart part missing CRLFCRLF header terminator')
        hdr_text = raw_part[:hdr_end].decode('latin1')
        payload = raw_part[hdr_end + 4:]
        headers = {}
        for line in hdr_text.split('\r\n'):
            if ':' in line:
                k, v = line.split(':', 1)
                headers[k.strip().lower()] = v.strip()
        cid = headers.get('content-id', '').strip()
        if cid.startswith('<') and cid.endswith('>'):
            cid = cid[1:-1]
        ctype = headers.get('content-type', 'application/octet-stream').split(';', 1)[0].strip()
        parts.append(dict(content_id=cid, content_type=ctype, content=payload))
        cursor = next_pos + 2

    if not parts:
        raise ValueError('Multipart body had zero parts')
    root_xml = parts[0]['content'].decode('utf-8')
    attachments = {p['content_id']: p for p in parts[1:] if p['content_id']}
    return root_xml, attachments


def package_mtom_response(root_xml: str, attachments: list, soap_action: str):
    boundary = f'----=_Part_ihe_peer_{uuid.uuid4().hex}'
    start_cid = 'root.message@ihe-peer.local'
    ctype = (
        f'multipart/related; boundary="{boundary}"; type="application/xop+xml"; '
        f'start="<{start_cid}>"; start-info="application/soap+xml; action=\\"{soap_action}\\""'
    )
    chunks = [
        f'--{boundary}\r\n'.encode('ascii'),
        b'Content-Type: application/xop+xml; charset=UTF-8; type="application/soap+xml"\r\n',
        b'Content-Transfer-Encoding: 8bit\r\n',
        f'Content-ID: <{start_cid}>\r\n\r\n'.encode('ascii'),
        root_xml.encode('utf-8'),
        b'\r\n',
    ]
    for cid, mime_type, content in attachments:
        chunks.extend([
            f'--{boundary}\r\n'.encode('ascii'),
            f'Content-Type: {mime_type}\r\n'.encode('ascii'),
            b'Content-Transfer-Encoding: binary\r\n',
            f'Content-ID: <{cid}>\r\n\r\n'.encode('ascii'),
            content,
            b'\r\n',
        ])
    chunks.append(f'--{boundary}--\r\n'.encode('ascii'))
    return ctype, b''.join(chunks)


def parse_slot_values(node) -> dict:
    slots = {}
    for child in node:
        if local_name(child.tag) == 'Slot':
            name = child.attrib.get('name', '')
            vals = []
            for vl in child:
                if local_name(vl.tag) == 'ValueList':
                    for v in vl:
                        if local_name(v.tag) == 'Value' and v.text:
                            vals.append(v.text)
            slots[name] = vals
    return slots


def decode_ebrim_list_literal(values: list) -> list:
    out = []
    for raw in values:
        s = raw.strip()
        if s.startswith('(') and s.endswith(')'):
            inner = s[1:-1]
            for item in re.findall(r"'([^']*)'", inner):
                out.append(item)
        else:
            out.append(s)
    return out


class XdsRepositoryState:
    def __init__(self, state_dir: Path, repo_uid: str, c14n_uri: str, peer_cert_der: bytes, peer_key_path: Path):
        self.state_dir = state_dir
        self.repo_dir = state_dir / 'repository'
        self.repo_dir.mkdir(parents=True, exist_ok=True)
        self.requests_log = state_dir / 'requests.jsonl'
        self.tls_errors_log = state_dir / 'tls-errors.jsonl'
        self.db_path = state_dir / 'registry.db'
        self.repo_uid = repo_uid
        self.c14n_uri = c14n_uri
        self.peer_cert_der = peer_cert_der
        self.peer_key_path = peer_key_path
        self.lock = threading.Lock()
        self.conn = sqlite3.connect(str(self.db_path), check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self._init_schema()

    def _init_schema(self):
        with self.lock:
            self.conn.executescript(
                '''
                CREATE TABLE IF NOT EXISTS submission_sets (
                    submission_set_unique_id TEXT PRIMARY KEY,
                    entry_uuid TEXT NOT NULL,
                    source_id TEXT NOT NULL,
                    patient_id TEXT NOT NULL,
                    submission_time TEXT NOT NULL,
                    author_person TEXT NOT NULL,
                    author_institution TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );
                CREATE TABLE IF NOT EXISTS documents (
                    entry_uuid TEXT PRIMARY KEY,
                    unique_id TEXT UNIQUE NOT NULL,
                    submission_set_unique_id TEXT NOT NULL,
                    repository_unique_id TEXT NOT NULL,
                    patient_id TEXT NOT NULL,
                    mime_type TEXT NOT NULL,
                    title TEXT NOT NULL,
                    class_code TEXT NOT NULL,
                    format_code TEXT NOT NULL,
                    type_code TEXT NOT NULL,
                    language_code TEXT NOT NULL,
                    creation_time TEXT NOT NULL,
                    author_person TEXT NOT NULL,
                    status TEXT NOT NULL,
                    size_bytes INTEGER NOT NULL,
                    sha256 TEXT NOT NULL,
                    blob_path TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );
                '''
            )
            self.conn.commit()

    def close(self):
        with self.lock:
            self.conn.close()

    def log_request(self, entry: dict):
        with self.lock:
            with self.requests_log.open('a', encoding='utf-8') as fh:
                fh.write(json.dumps(entry) + '\n')
                fh.flush()

    def log_tls_error(self, detail: str):
        with self.lock:
            with self.tls_errors_log.open('a', encoding='utf-8') as fh:
                fh.write(json.dumps(dict(timestamp=utc_iso(), detail=str(detail))) + '\n')
                fh.flush()

    def sign(self, action_uri: str, body_id: str, body_node: RawXmlNode, extra_ns: list) -> str:
        return sign_raw_envelope(
            action_uri,
            body_id,
            body_node,
            extra_ns,
            self.peer_cert_der,
            self.peer_key_path,
            self.c14n_uri,
        )

    def handle_iti41(self, content_type: str, raw_body: bytes):
        root_xml, attachments = parse_multipart_related(content_type, raw_body)
        verify_wss_signature(root_xml, self.c14n_uri)
        root = ET.fromstring(root_xml)

        rol = next((el for el in root.iter() if local_name(el.tag) == 'RegistryObjectList'), None)
        if rol is None:
            raise ValueError('SubmitObjectsRequest missing RegistryObjectList')

        rp = next((c for c in rol if local_name(c.tag) == 'RegistryPackage'), None)
        if rp is None:
            raise ValueError('RegistryObjectList missing RegistryPackage')

        ss_meta = dict(
            entry_uuid=rp.attrib.get('id', ''),
            unique_id='',
            source_id='',
            patient_id='',
            submission_time='',
            author_person='',
            author_institution='',
        )
        rp_slots = parse_slot_values(rp)
        if rp_slots.get('submissionTime'):
            ss_meta['submission_time'] = rp_slots['submissionTime'][0]
        for c in rp:
            ln = local_name(c.tag)
            if ln == 'ExternalIdentifier':
                scheme = c.attrib.get('identificationScheme', '')
                val = c.attrib.get('value', '')
                if scheme == SS_UNIQUE_ID:
                    ss_meta['unique_id'] = val
                elif scheme == SS_SOURCE_ID:
                    ss_meta['source_id'] = val
                elif scheme == SS_PATIENT_ID:
                    ss_meta['patient_id'] = val
            elif ln == 'Classification':
                cls_slots = parse_slot_values(c)
                if cls_slots.get('authorPerson'):
                    ss_meta['author_person'] = cls_slots['authorPerson'][0]
                if cls_slots.get('authorInstitution'):
                    ss_meta['author_institution'] = cls_slots['authorInstitution'][0]

        docs = []
        for eo in rol:
            if local_name(eo.tag) != 'ExtrinsicObject':
                continue
            eo_slots = parse_slot_values(eo)
            inc = next((c for c in eo if local_name(c.tag) == 'Include'), None)
            if inc is None:
                raise ValueError('ExtrinsicObject missing xop:Include')
            href = inc.attrib.get('href', '')
            if not href.startswith('cid:'):
                raise ValueError(f'Invalid xop:Include href {href!r}')
            cid = href[4:]
            if cid not in attachments:
                raise ValueError(f'Missing MTOM attachment for cid {cid!r}')
            payload = attachments[cid]['content']
            doc_info = dict(
                entry_uuid=eo.attrib.get('id', ''),
                mime_type=eo.attrib.get('mimeType', 'application/octet-stream'),
                unique_id='',
                patient_id=ss_meta['patient_id'],
                creation_time=(eo_slots.get('creationTime') or [''])[0],
                language_code=(eo_slots.get('languageCode') or [''])[0],
                title='',
                class_code='',
                format_code='',
                type_code='',
                author_person=ss_meta['author_person'],
                payload=payload,
                size_bytes=len(payload),
                sha256=hashlib.sha256(payload).hexdigest(),
            )
            for c in eo:
                ln = local_name(c.tag)
                if ln == 'Name':
                    ls = next((x for x in c if local_name(x.tag) == 'LocalizedString'), None)
                    if ls is not None:
                        doc_info['title'] = ls.attrib.get('value', '')
                elif ln == 'ExternalIdentifier':
                    scheme = c.attrib.get('identificationScheme', '')
                    val = c.attrib.get('value', '')
                    if scheme == DOC_UNIQUE_ID:
                        doc_info['unique_id'] = val
                    elif scheme == DOC_PATIENT_ID and val:
                        doc_info['patient_id'] = val
                elif ln == 'Classification':
                    scheme = c.attrib.get('classificationScheme', '')
                    rep = c.attrib.get('nodeRepresentation', '')
                    if scheme == DOC_CLASS_CODE:
                        doc_info['class_code'] = rep
                    elif scheme == DOC_FORMAT_CODE:
                        doc_info['format_code'] = rep
                    elif scheme == DOC_TYPE_CODE:
                        doc_info['type_code'] = rep
            if not doc_info['unique_id'] or not doc_info['entry_uuid']:
                raise ValueError('ExtrinsicObject missing unique_id or entry_uuid')
            docs.append(doc_info)

        if not docs:
            raise ValueError('SubmitObjectsRequest contained no ExtrinsicObject')

        conflict_error = None
        now = utc_iso()
        with self.lock:
            for d in docs:
                row = self.conn.execute(
                    'SELECT sha256 FROM documents WHERE unique_id = ?',
                    (d['unique_id'],),
                ).fetchone()
                if row is not None:
                    if row['sha256'] != d['sha256']:
                        conflict_error = (
                            'XDSNonIdenticalHash',
                            f'Document uniqueId {d["unique_id"]} already registered with different SHA-256 hash',
                        )
                    else:
                        conflict_error = (
                            'XDSDuplicateUniqueIdInRegistry',
                            f'Document uniqueId {d["unique_id"]} already registered',
                        )
                    break

            if conflict_error is None:
                for d in docs:
                    blob_file = self.repo_dir / f'{d["sha256"]}.bin'
                    blob_file.write_bytes(d['payload'])
                    d['blob_path'] = str(blob_file)
                self.conn.execute(
                    '''
                    INSERT INTO submission_sets(
                        submission_set_unique_id, entry_uuid, source_id, patient_id,
                        submission_time, author_person, author_institution, created_at
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                    ''',
                    (
                        ss_meta['unique_id'],
                        ss_meta['entry_uuid'],
                        ss_meta['source_id'],
                        ss_meta['patient_id'],
                        ss_meta['submission_time'],
                        ss_meta['author_person'],
                        ss_meta['author_institution'],
                        now,
                    ),
                )
                for d in docs:
                    self.conn.execute(
                        '''
                        INSERT INTO documents(
                            entry_uuid, unique_id, submission_set_unique_id, repository_unique_id,
                            patient_id, mime_type, title, class_code, format_code, type_code,
                            language_code, creation_time, author_person, status, size_bytes,
                            sha256, blob_path, created_at
                        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                        ''',
                        (
                            d['entry_uuid'],
                            d['unique_id'],
                            ss_meta['unique_id'],
                            self.repo_uid,
                            d['patient_id'],
                            d['mime_type'],
                            d['title'],
                            d['class_code'],
                            d['format_code'],
                            d['type_code'],
                            d['language_code'],
                            d['creation_time'],
                            d['author_person'],
                            STATUS_APPROVED,
                            d['size_bytes'],
                            d['sha256'],
                            d['blob_path'],
                            now,
                        ),
                    )
                self.conn.commit()

        body_id = f'body-iti41-{uuid.uuid4().hex[:10]}'
        body = RawXmlNode('soap:Body', [('wsu:Id', body_id)])
        if conflict_error is not None:
            rr = body.child('rs:RegistryResponse', [('status', STATUS_FAILURE)])
            el = rr.child('rs:RegistryErrorList', [('highestSeverity', 'urn:oasis:names:tc:ebxml-regrep:ErrorSeverityType:Error')])
            el.child('rs:RegistryError', [
                ('codeContext', conflict_error[1]),
                ('errorCode', conflict_error[0]),
                ('severity', 'urn:oasis:names:tc:ebxml-regrep:ErrorSeverityType:Error'),
            ])
        else:
            body.child('rs:RegistryResponse', [('status', STATUS_SUCCESS)])

        xml = self.sign(
            'urn:ihe:iti:2007:RegisterDocumentSet-bResponse',
            body_id,
            body,
            [('xmlns:rs', RS)],
        )
        return xml, ss_meta['unique_id'], [d['unique_id'] for d in docs], conflict_error

    def _build_extrinsic_node(self, row: sqlite3.Row) -> RawXmlNode:
        eo = RawXmlNode(
            'rim:ExtrinsicObject',
            [
                ('id', row['entry_uuid']),
                ('mimeType', row['mime_type']),
                ('status', row['status']),
                ('objectType', 'urn:uuid:7edca82f-054d-47f2-a032-9b2a5b5186c1'),
            ],
        )
        for slot_name, slot_val in (
            ('creationTime', row['creation_time']),
            ('repositoryUniqueId', row['repository_unique_id']),
            ('size', str(row['size_bytes'])),
            ('hash', row['sha256']),
            ('authorPerson', row['author_person']),
        ):
            if slot_val:
                sl = eo.child('rim:Slot', [('name', slot_name)])
                vl = sl.child('rim:ValueList')
                vl.child('rim:Value', text=slot_val)
        if row['title']:
            nm = eo.child('rim:Name')
            nm.child('rim:LocalizedString', [('value', row['title'])])
        for scheme, val in (
            (DOC_CLASS_CODE, row['class_code']),
            (DOC_FORMAT_CODE, row['format_code']),
            (DOC_TYPE_CODE, row['type_code']),
        ):
            if val:
                eo.child('rim:Classification', [
                    ('classificationScheme', scheme),
                    ('nodeRepresentation', val),
                ])
        eo.child('rim:ExternalIdentifier', [
            ('identificationScheme', DOC_UNIQUE_ID),
            ('value', row['unique_id']),
        ])
        eo.child('rim:ExternalIdentifier', [
            ('identificationScheme', DOC_PATIENT_ID),
            ('value', row['patient_id']),
        ])
        return eo

    def handle_iti18(self, raw_body: bytes, unsigned: bool = False):
        xml_text = raw_body.decode('utf-8')
        verify_wss_signature(xml_text, self.c14n_uri)
        root = ET.fromstring(xml_text)

        aq = next((el for el in root.iter() if local_name(el.tag) == 'AdhocQuery'), None)
        if aq is None:
            raise ValueError('AdhocQueryRequest missing rim:AdhocQuery')
        query_id = aq.attrib.get('id', '')
        slots = parse_slot_values(aq)

        with self.lock:
            if query_id == FIND_DOCUMENTS_ID:
                patients = decode_ebrim_list_literal(slots.get('$XDSDocumentEntryPatientId', []))
                if not patients:
                    raise ValueError('FindDocuments missing $XDSDocumentEntryPatientId')
                statuses = decode_ebrim_list_literal(slots.get('$XDSDocumentEntryStatus', [])) or [STATUS_APPROVED]
                time_from = (decode_ebrim_list_literal(slots.get('$XDSDocumentEntryCreationTimeFrom', [])) or [None])[0]
                time_to = (decode_ebrim_list_literal(slots.get('$XDSDocumentEntryCreationTimeTo', [])) or [None])[0]
                placeholders = ','.join('?' for _ in statuses)
                sql = f'SELECT * FROM documents WHERE patient_id = ? AND status IN ({placeholders})'
                params = [patients[0], *statuses]
                if time_from:
                    sql += ' AND creation_time >= ?'
                    params.append(time_from)
                if time_to:
                    sql += ' AND creation_time <= ?'
                    params.append(time_to)
                sql += ' ORDER BY rowid ASC'
                rows = self.conn.execute(sql, params).fetchall()
            elif query_id == GET_DOCUMENTS_ID:
                uuids = decode_ebrim_list_literal(slots.get('$XDSDocumentEntryEntryUUID', []))
                if not uuids:
                    raise ValueError('GetDocuments missing $XDSDocumentEntryEntryUUID')
                placeholders = ','.join('?' for _ in uuids)
                rows = self.conn.execute(
                    f'SELECT * FROM documents WHERE entry_uuid IN ({placeholders}) ORDER BY rowid ASC',
                    uuids,
                ).fetchall()
            else:
                raise ValueError(f'Unknown StoredQuery id {query_id!r}')

        body_id = f'body-iti18-{uuid.uuid4().hex[:10]}'
        body = RawXmlNode('soap:Body', [('wsu:Id', body_id)])
        aqr = body.child('query:AdhocQueryResponse', [('status', STATUS_SUCCESS)])
        rol = aqr.child('rim:RegistryObjectList')
        for row in rows:
            rol.add(self._build_extrinsic_node(row))

        if unsigned:
            ts_id = f'ts-unsigned-{uuid.uuid4().hex[:10]}'
            bst_id = f'bst-unsigned-{uuid.uuid4().hex[:10]}'
            env = RawXmlNode('soap:Envelope', [
                ('xmlns:soap', SOAP_ENV),
                ('xmlns:wsa', WSA),
                ('xmlns:wsse', WSSE),
                ('xmlns:wsu', WSU),
                ('xmlns:query', QUERY),
                ('xmlns:rim', RIM),
            ])
            hdr = env.child('soap:Header')
            hdr.child('wsa:Action', [('soap:mustUnderstand', 'true')], text='urn:ihe:iti:2007:RegistryStoredQueryResponse')
            sec = hdr.child('wsse:Security')
            ts = sec.child('wsu:Timestamp', [('wsu:Id', ts_id)])
            ts.child('wsu:Created', text=utc_iso())
            sec.child(
                'wsse:BinarySecurityToken',
                [
                    ('wsu:Id', bst_id),
                    ('EncodingType', 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary'),
                    ('ValueType', 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-x509-token-profile-1.0#X509v3'),
                ],
                text=base64.b64encode(self.peer_cert_der).decode('ascii'),
            )
            env.add(body)
            return '<?xml version="1.0" encoding="UTF-8"?>' + env.render(), query_id, len(rows)

        xml = self.sign(
            'urn:ihe:iti:2007:RegistryStoredQueryResponse',
            body_id,
            body,
            [('xmlns:query', QUERY), ('xmlns:rim', RIM)],
        )
        return xml, query_id, len(rows)

    def handle_iti43(self, raw_body: bytes, inline: bool = False, tamper: bool = False):
        xml_text = raw_body.decode('utf-8')
        verify_wss_signature(xml_text, self.c14n_uri)
        root = ET.fromstring(xml_text)

        doc_req = next((el for el in root.iter() if local_name(el.tag) == 'DocumentRequest'), None)
        if doc_req is None:
            raise ValueError('RetrieveDocumentSetRequest missing DocumentRequest')
        repo_uid = ''
        doc_uid = ''
        for child in doc_req:
            ln = local_name(child.tag)
            if ln == 'RepositoryUniqueId' and child.text:
                repo_uid = child.text.strip()
            elif ln == 'DocumentUniqueId' and child.text:
                doc_uid = child.text.strip()

        row = None
        if repo_uid == self.repo_uid and doc_uid and not tamper:
            with self.lock:
                row = self.conn.execute(
                    'SELECT * FROM documents WHERE unique_id = ? AND repository_unique_id = ?',
                    (doc_uid, repo_uid),
                ).fetchone()

        body_id = f'body-iti43-{uuid.uuid4().hex[:10]}'
        body = RawXmlNode('soap:Body', [('wsu:Id', body_id)])
        rdsr = body.child('xdsb:RetrieveDocumentSetResponse')

        if tamper:
            cid = f'doc-tamper-{uuid.uuid4().hex[:10]}@ihe-peer.local'
            rdsr.child('rs:RegistryResponse', [('status', STATUS_SUCCESS)])
            dr = rdsr.child('xdsb:DocumentResponse')
            dr.child('xdsb:RepositoryUniqueId', text=repo_uid or self.repo_uid)
            dr.child('xdsb:DocumentUniqueId', text=doc_uid or '1.2.3.4')
            dr.child('xdsb:mimeType', text='application/dicom')
            doc_el = dr.child('xdsb:Document')
            doc_el.child('xop:Include', [('href', f'cid:{cid}')])
            root_xml = self.sign(
                'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
                body_id,
                body,
                [('xmlns:xdsb', XDSB), ('xmlns:rs', RS), ('xmlns:xop', XOP)],
            )
            tampered_xml = root_xml.replace('application/dicom', 'application/evil_', 1)
            ctype, mtom_bytes = package_mtom_response(
                tampered_xml,
                [(cid, 'application/dicom', b'DICM-tampered-test')],
                'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
            )
            return ctype, mtom_bytes, False

        if row is None:
            rr = rdsr.child('rs:RegistryResponse', [('status', STATUS_FAILURE)])
            el = rr.child('rs:RegistryErrorList', [('highestSeverity', 'urn:oasis:names:tc:ebxml-regrep:ErrorSeverityType:Error')])
            el.child('rs:RegistryError', [
                ('codeContext', f'Document not found for repository={repo_uid} uniqueId={doc_uid}'),
                ('errorCode', 'XDSDocumentUniqueIdError'),
                ('severity', 'urn:oasis:names:tc:ebxml-regrep:ErrorSeverityType:Error'),
            ])
            root_xml = self.sign(
                'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
                body_id,
                body,
                [('xmlns:xdsb', XDSB), ('xmlns:rs', RS), ('xmlns:xop', XOP)],
            )
            return 'application/soap+xml; charset=UTF-8', root_xml.encode('utf-8'), False

        payload = Path(row['blob_path']).read_bytes()
        rdsr.child('rs:RegistryResponse', [('status', STATUS_SUCCESS)])
        dr = rdsr.child('xdsb:DocumentResponse')
        dr.child('xdsb:RepositoryUniqueId', text=row['repository_unique_id'])
        dr.child('xdsb:DocumentUniqueId', text=row['unique_id'])
        dr.child('xdsb:mimeType', text=row['mime_type'])
        doc_el = dr.child('xdsb:Document')
        if inline:
            doc_el.text = base64.b64encode(payload).decode('ascii')
            root_xml = self.sign(
                'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
                body_id,
                body,
                [('xmlns:xdsb', XDSB), ('xmlns:rs', RS), ('xmlns:xop', XOP)],
            )
            return 'application/soap+xml; charset=UTF-8', root_xml.encode('utf-8'), True

        cid = f'doc-{uuid.uuid4().hex[:12]}@ihe-peer.local'
        doc_el.child('xop:Include', [('href', f'cid:{cid}')])
        root_xml = self.sign(
            'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
            body_id,
            body,
            [('xmlns:xdsb', XDSB), ('xmlns:rs', RS), ('xmlns:xop', XOP)],
        )
        ctype, mtom_bytes = package_mtom_response(
            root_xml,
            [(cid, row['mime_type'], payload)],
            'urn:ihe:iti:2007:RetrieveDocumentSetResponse',
        )
        return ctype, mtom_bytes, True


class XdsHandler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, _fmt, *_args):
        return

    def _send_bytes(self, status: int, content_type: str, payload: bytes):
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(payload)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        parsed = urlparse(self.path)
        if parsed.path == '/health':
            body = json.dumps(dict(status='ok', repository_uid=self.server.state.repo_uid)).encode('utf-8')
            self._send_bytes(200, 'application/json', body)
            return
        self._send_bytes(404, 'text/plain', b'not found')

    def do_POST(self):
        parsed = urlparse(self.path)
        length = int(self.headers.get('Content-Length', '0'))
        raw_body = self.rfile.read(length) if length > 0 else b''
        content_type = self.headers.get('Content-Type', '')
        qs = parse_qs(parsed.query)
        state: XdsRepositoryState = self.server.state
        try:
            if parsed.path == '/iti41':
                xml, ss_uid, doc_uids, conflict = state.handle_iti41(content_type, raw_body)
                state.log_request(dict(
                    transaction='ITI-41', path=parsed.path, status=200,
                    submission_set_unique_id=ss_uid, document_unique_ids=doc_uids,
                    conflict=conflict[0] if conflict else None,
                ))
                self._send_bytes(200, 'application/soap+xml; charset=UTF-8', xml.encode('utf-8'))
            elif parsed.path == '/iti18':
                xml, qid, count = state.handle_iti18(raw_body, unsigned=False)
                state.log_request(dict(transaction='ITI-18', path=parsed.path, status=200, query_id=qid, result_count=count))
                self._send_bytes(200, 'application/soap+xml; charset=UTF-8', xml.encode('utf-8'))
            elif parsed.path == '/iti43':
                inline = qs.get('mode', [''])[0] == 'inline'
                ctype, body, found = state.handle_iti43(raw_body, inline=inline, tamper=False)
                state.log_request(dict(transaction='ITI-43', path=self.path, status=200, inline=inline, found=found))
                self._send_bytes(200, ctype, body)
            elif parsed.path in ('/iti41-fault', '/iti18-fault'):
                fault = (
                    '<?xml version="1.0" encoding="UTF-8"?>'
                    '<soap:Envelope xmlns:soap="http://www.w3.org/2003/05/soap-envelope">'
                    '<soap:Body><soap:Fault><soap:Code><soap:Value>soap:Receiver</soap:Value></soap:Code>'
                    '<soap:Reason><soap:Text xml:lang="en">Simulated SOAP 1.2 Registry Fault</soap:Text></soap:Reason>'
                    '</soap:Fault></soap:Body></soap:Envelope>'
                ).encode('utf-8')
                state.log_request(dict(transaction='FAULT', path=parsed.path, status=500))
                self._send_bytes(500, 'application/soap+xml; charset=UTF-8', fault)
            elif parsed.path == '/iti43-tampered':
                ctype, body, _ = state.handle_iti43(raw_body, inline=False, tamper=True)
                state.log_request(dict(transaction='ITI-43-TAMPERED', path=parsed.path, status=200))
                self._send_bytes(200, ctype, body)
            elif parsed.path == '/iti18-unsigned':
                xml, qid, count = state.handle_iti18(raw_body, unsigned=True)
                state.log_request(dict(transaction='ITI-18-UNSIGNED', path=parsed.path, status=200, query_id=qid, result_count=count))
                self._send_bytes(200, 'application/soap+xml; charset=UTF-8', xml.encode('utf-8'))
            elif parsed.path == '/iti43-bad-mtom':
                state.log_request(dict(transaction='ITI-43-BAD-MTOM', path=parsed.path, status=200))
                self._send_bytes(200, 'multipart/related; boundary="broken-boundary"', b'corrupted-not-mime-content')
            else:
                self._send_bytes(404, 'text/plain', b'unknown endpoint')
        except Exception as exc:
            state.log_request(dict(transaction='ERROR', path=parsed.path, status=400, error=str(exc)))
            self._send_bytes(400, 'text/plain', str(exc).encode('utf-8'))


class MtlsXdsHttpServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, server_address, handler_class, ssl_ctx, state):
        super().__init__(server_address, handler_class)
        self.ssl_ctx = ssl_ctx
        self.state = state

    def finish_request(self, request, client_address):
        try:
            tls_sock = self.ssl_ctx.wrap_socket(request, server_side=True)
        except (ssl.SSLError, OSError) as exc:
            self.state.log_tls_error(f'{client_address}: {exc}')
            try:
                request.close()
            except OSError:
                pass
            return
        try:
            self.RequestHandlerClass(tls_sock, client_address, self)
        finally:
            try:
                tls_sock.close()
            except OSError:
                pass


def pem_to_der(pem_path: Path) -> bytes:
    lines = [line.strip() for line in pem_path.read_text(encoding='utf-8').splitlines()
             if line.strip() and not line.strip().startswith('-----')]
    return base64.b64decode(''.join(lines))


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--ca', required=True)
    parser.add_argument('--cert', required=True)
    parser.add_argument('--key', required=True)
    parser.add_argument('--sign-cert', required=True)
    parser.add_argument('--sign-key', required=True)
    parser.add_argument('--state-dir', required=True)
    parser.add_argument('--repo-uid', default='1.2.826.0.1.3680043.10.543.1325.2')
    parser.add_argument('--c14n-uri', default=DEFAULT_C14N_URI)
    parser.add_argument('--tls-max', choices=['', '1.2', '1.3'], default='')
    parser.add_argument('--ready-file', default='')
    return parser.parse_args()


def main():
    args = parse_args()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    if args.tls_max == '1.2':
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    elif args.tls_max == '1.3':
        ctx.maximum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_cert_chain(args.cert, args.key)
    ctx.load_verify_locations(args.ca)
    ctx.verify_mode = ssl.CERT_REQUIRED

    state = XdsRepositoryState(
        state_dir=Path(args.state_dir),
        repo_uid=args.repo_uid,
        c14n_uri=args.c14n_uri,
        peer_cert_der=pem_to_der(Path(args.sign_cert)),
        peer_key_path=Path(args.sign_key),
    )
    server = MtlsXdsHttpServer((args.host, args.port), XdsHandler, ctx, state)
    if args.ready_file:
        Path(args.ready_file).write_text(f'{server.server_port}\n', encoding='utf-8')

    def handle_signal(_signum, _frame):
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, handle_signal)
    signal.signal(signal.SIGINT, handle_signal)

    try:
        server.serve_forever(poll_interval=0.2)
    finally:
        server.server_close()
        state.close()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
