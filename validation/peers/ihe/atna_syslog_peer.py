#!/usr/bin/env python3
"""Independent RFC 5425 TLS syslog / OpenATNA-compatible Audit Record Repository (#1325).

Accepts mTLS syslog connections using only the Python standard library, decodes
persistent multi-frame RFC 5425 octet-counting streams, checks RFC 5424 headers
plus BOM and RFC 3881 / DICOM PS3.15 <AuditMessage> XML payloads, and appends one
structured JSON record per received audit message. Shares no PACS code.
"""
import argparse
from datetime import datetime
import hashlib
from pathlib import Path
import json
import signal
import socket
import ssl
import sys
import threading
import xml.etree.ElementTree as ET


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--ca', required=True)
    parser.add_argument('--cert', required=True)
    parser.add_argument('--key', required=True)
    parser.add_argument('--state-dir', required=True)
    parser.add_argument('--private-dir', default='')
    parser.add_argument('--expected-pri', default='<86>1')
    parser.add_argument('--ready-file', default='')
    return parser.parse_args()


def pop_rfc5425_frames(buffer):
    """Extract all complete RFC 5425 octet-counting frames from a mutable bytearray."""
    extracted = []
    while buffer:
        sep = bytes(buffer).find(b' ')
        if sep < 0:
            if len(buffer) > 16 and not bytes(buffer).isdigit():
                raise ValueError('Invalid syslog octet-counting length prefix')
            break
        prefix = bytes(buffer[:sep])
        if not prefix or not prefix.isdigit() or prefix.startswith(b'0'):
            raise ValueError(f'Invalid syslog frame length prefix: {prefix!r}')
        frame_len = int(prefix)
        if frame_len <= 0 or frame_len > 10 * 1024 * 1024:
            raise ValueError(f'Out-of-range syslog frame length: {frame_len}')
        frame_start = sep + 1
        frame_end = frame_start + frame_len
        if len(buffer) < frame_end:
            break
        extracted.append(bytes(buffer[frame_start:frame_end]))
        del buffer[:frame_end]
    return extracted


def validate_rfc5424_and_audit(raw_message, expected_pri='<86>1'):
    """Validate an RFC 5424 syslog record carrying UTF-8 BOM + RFC 3881 AuditMessage XML."""
    header, bom, xml_bytes = raw_message.partition(b'\xef\xbb\xbf')
    if not bom:
        raise ValueError('Missing UTF-8 BOM between RFC 5424 header and XML payload')
    try:
        parts = header.decode('ascii').split()
    except UnicodeDecodeError as exc:
        raise ValueError(f'Non-ASCII RFC 5424 header: {exc}') from exc
    if len(parts) != 7:
        raise ValueError(f'Expected 7 RFC 5424 header fields, got {len(parts)}: {parts}')
    pri, ts_str, hostname, app_name, procid, msgid, structured_data = parts
    if expected_pri and pri != expected_pri:
        raise ValueError(f'Unexpected syslog PRI/VERSION {pri!r}, expected {expected_pri!r}')
    if msgid != 'IHE+RFC-3881':
        raise ValueError(f'Unexpected RFC 5424 MSGID {msgid!r}')
    if procid != '-' or structured_data != '-':
        raise ValueError(f'Expected NIL PROCID/SD, got procid={procid!r} sd={structured_data!r}')
    ts_parsed = datetime.fromisoformat(ts_str.replace('Z', '+00:00'))
    if ts_parsed.tzinfo is None:
        raise ValueError('RFC 5424 timestamp lacks timezone offset')

    root = ET.fromstring(xml_bytes)
    if root.tag != 'AuditMessage':
        raise ValueError(f'Unexpected root XML tag {root.tag!r}')
    event = root.find('EventIdentification')
    if event is None:
        raise ValueError('AuditMessage missing EventIdentification')
    action = event.get('EventActionCode', '')
    outcome = event.get('EventOutcomeIndicator', '')
    event_dt = event.get('EventDateTime', '')
    if not action or not outcome or not event_dt:
        raise ValueError('EventIdentification missing required attributes')
    dt_parsed = datetime.fromisoformat(event_dt.replace('Z', '+00:00'))
    if dt_parsed.tzinfo is None:
        raise ValueError('AuditMessage EventDateTime lacks timezone offset')

    event_id_el = event.find('EventID')
    if event_id_el is None or not event_id_el.get('csd-code'):
        raise ValueError('EventIdentification missing EventID csd-code')
    type_codes = [el.get('csd-code', '') for el in event.findall('EventTypeCode') if el.get('csd-code')]
    audit_src = root.find('AuditSourceIdentification')
    if audit_src is None or not audit_src.get('AuditSourceID'):
        raise ValueError('AuditMessage missing AuditSourceIdentification/@AuditSourceID')

    participants = []
    for ap in root.findall('ActiveParticipant'):
        participants.append(dict(
            user_id=ap.get('UserID', ''),
            is_requestor=ap.get('UserIsRequestor', ''),
            roles=[r.get('csd-code', '') for r in ap.findall('RoleIDCode')],
        ))
    objects = []
    for po in root.findall('ParticipantObjectIdentification'):
        id_type = po.find('ParticipantObjectIDTypeCode')
        details = [dict(type=d.get('type', ''), value=d.get('value', ''))
                   for d in po.findall('ParticipantObjectDetail')]
        objects.append(dict(
            type_code=po.get('ParticipantObjectTypeCode', ''),
            role=po.get('ParticipantObjectTypeCodeRole', ''),
            object_id=po.get('ParticipantObjectID', ''),
            id_type_code=id_type.get('csd-code', '') if id_type is not None else '',
            details=details,
        ))

    return dict(
        sha256=hashlib.sha256(raw_message).hexdigest(),
        pri=pri,
        syslog_timestamp=ts_str,
        hostname=hostname,
        app_name=app_name,
        msgid=msgid,
        event_action=action,
        event_outcome=outcome,
        event_date_time=event_dt,
        event_id_code=event_id_el.get('csd-code', ''),
        event_type_codes=type_codes,
        audit_source_id=audit_src.get('AuditSourceID', ''),
        participants=participants,
        objects=objects,
    )


class AtnaSyslogServer:
    def __init__(self, args):
        self.args = args
        self.state_dir = Path(args.state_dir)
        self.state_dir.mkdir(parents=True, exist_ok=True)
        self.events_path = self.state_dir / 'audit-events.jsonl'
        self.errors_path = self.state_dir / 'errors.jsonl'
        self.private_dir = Path(args.private_dir) if args.private_dir else None
        if self.private_dir:
            self.private_dir.mkdir(parents=True, mode=0o700, exist_ok=True)
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._workers = []
        self._seq = 0

        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        self.ctx.load_cert_chain(args.cert, args.key)
        self.ctx.load_verify_locations(args.ca)
        self.ctx.verify_mode = ssl.CERT_REQUIRED

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((args.host, args.port))
        self.sock.listen(64)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]

    def _record_event(self, record):
        with self._lock:
            self._seq += 1
            record['seq'] = self._seq
            with self.events_path.open('a', encoding='utf-8') as fh:
                fh.write(json.dumps(record) + '\n')
                fh.flush()

    def _record_raw(self, seq, raw_message):
        if self.private_dir:
            (self.private_dir / f'audit-{seq}.syslog').write_bytes(raw_message)

    def _record_error(self, kind, detail):
        entry = dict(kind=kind, detail=str(detail))
        with self._lock:
            with self.errors_path.open('a', encoding='utf-8') as fh:
                fh.write(json.dumps(entry) + '\n')
                fh.flush()

    def _handle_client(self, raw_conn, addr):
        buf = bytearray()
        try:
            raw_conn.settimeout(2.0)
            with self.ctx.wrap_socket(raw_conn, server_side=True) as tls:
                tls.settimeout(0.25)
                peer_der = tls.getpeercert(binary_form=True)
                peer_sha = hashlib.sha256(peer_der).hexdigest() if peer_der else ''
                tls_ver = tls.version()
                while not self._stop.is_set():
                    try:
                        chunk = tls.recv(65536)
                    except (socket.timeout, ssl.SSLWantReadError):
                        continue
                    except ssl.SSLEOFError:
                        break
                    if not chunk:
                        break
                    buf.extend(chunk)
                    for frame in pop_rfc5425_frames(buf):
                        parsed = validate_rfc5424_and_audit(frame, self.args.expected_pri)
                        parsed['peer_addr'] = f'{addr[0]}:{addr[1]}'
                        parsed['client_cert_sha256'] = peer_sha
                        parsed['tls_version'] = tls_ver
                        self._record_event(parsed)
                        self._record_raw(parsed['seq'], frame)
                if buf:
                    self._record_error('truncated_frame', f'{len(buf)} trailing bytes from {addr}')
        except (ssl.SSLError, OSError, ValueError, ET.ParseError) as exc:
            self._record_error(type(exc).__name__, exc)
        finally:
            try:
                raw_conn.close()
            except OSError:
                pass

    def serve(self):
        if self.args.ready_file:
            Path(self.args.ready_file).write_text(f'{self.port}\n', encoding='utf-8')
        try:
            while not self._stop.is_set():
                try:
                    conn, addr = self.sock.accept()
                except socket.timeout:
                    continue
                t = threading.Thread(target=self._handle_client, args=(conn, addr))
                t.start()
                with self._lock:
                    self._workers = [w for w in self._workers if w.is_alive()]
                    self._workers.append(t)
        finally:
            self.sock.close()
            for w in list(self._workers):
                w.join(timeout=5.0)

    def stop(self):
        self._stop.set()


def main():
    args = parse_args()
    server = AtnaSyslogServer(args)

    def handle_signal(_signum, _frame):
        server.stop()

    signal.signal(signal.SIGTERM, handle_signal)
    signal.signal(signal.SIGINT, handle_signal)
    server.serve()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
