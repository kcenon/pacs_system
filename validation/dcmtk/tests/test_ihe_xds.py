"""Unit checks for IHE XDS.b/ATNA peers, XML/RFC 5425 framing, compose topology, and features.json."""
import ast
import json
from pathlib import Path
import sys
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[3]
PEERS = ROOT / 'validation/peers/ihe'
sys.path.insert(0, str(ROOT / 'validation/dcmtk'))
sys.path.insert(0, str(PEERS))

import atna_syslog_peer
import xds_peer
from report import validate_manifest


class PeerIndependenceTests(unittest.TestCase):
    def test_ihe_peers_share_no_pacs_code(self):
        stdlib = set(sys.stdlib_module_names)
        for path in sorted(PEERS.glob('*.py')):
            tree = ast.parse(path.read_text(encoding='utf-8'))
            modules = set()
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    modules |= {alias.name.split('.')[0] for alias in node.names}
                elif isinstance(node, ast.ImportFrom):
                    modules.add((node.module or '').split('.')[0])
            self.assertLessEqual(modules, stdlib, f'{path.name} imported non-stdlib modules: {modules - stdlib}')
            text = path.read_text(encoding='utf-8')
            for forbidden in ('pacs_server', 'build/bin', 'kcenon::', 'include/kcenon', 'import pacs', 'from pacs'):
                self.assertNotIn(forbidden, text, f'{path.name} references PACS identifier {forbidden!r}')


class AtnaFramingTests(unittest.TestCase):
    def test_rfc5425_multi_frame_and_partial_buffering(self):
        xml = (
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<AuditMessage>'
            '<EventIdentification EventActionCode="C" EventDateTime="2026-05-10T12:00:00.123Z" EventOutcomeIndicator="0">'
            '<EventID csd-code="110106" codeSystemName="DCM" originalText="Export"/>'
            '<EventTypeCode csd-code="ITI-41" codeSystemName="IHETransactions"/>'
            '</EventIdentification>'
            '<ActiveParticipant UserID="SRC" UserIsRequestor="true"/>'
            '<AuditSourceIdentification AuditSourceID="PACS_IHE_NET"/>'
            '<ParticipantObjectIdentification ParticipantObjectTypeCode="2" ParticipantObjectTypeCodeRole="3" '
            'ParticipantObjectID="1.2.3.4.5"><ParticipantObjectIDTypeCode csd-code="urn:ihe:iti:xds:2013:uniqueId"/>'
            '</ParticipantObjectIdentification>'
            '</AuditMessage>'
        )
        msg = (
            b'<86>1 2026-05-10T12:00:00.123Z host app - IHE+RFC-3881 - \xef\xbb\xbf'
            + xml.encode('utf-8')
        )
        frame = f'{len(msg)} '.encode('ascii') + msg
        stream = frame + frame[:25]
        buf = bytearray(stream)

        first = atna_syslog_peer.pop_rfc5425_frames(buf)
        self.assertEqual(first, [msg])
        self.assertEqual(bytes(buf), frame[:25])

        buf.extend(frame[25:])
        second = atna_syslog_peer.pop_rfc5425_frames(buf)
        self.assertEqual(second, [msg])
        self.assertEqual(len(buf), 0)

        parsed = atna_syslog_peer.validate_rfc5424_and_audit(first[0])
        self.assertEqual(parsed['event_id_code'], '110106')
        self.assertEqual(parsed['event_action'], 'C')
        self.assertEqual(parsed['event_type_codes'], ['ITI-41'])
        self.assertEqual(parsed['objects'][0]['object_id'], '1.2.3.4.5')

    def test_rejects_malformed_rfc5425_length_and_missing_bom(self):
        with self.assertRaises(ValueError):
            atna_syslog_peer.pop_rfc5425_frames(bytearray(b'05 hello'))
        with self.assertRaises(ValueError):
            atna_syslog_peer.pop_rfc5425_frames(bytearray(b'abc hello'))
        with self.assertRaises(ValueError):
            atna_syslog_peer.validate_rfc5424_and_audit(b'<86>1 2026-05-10T12:00:00Z h a - IHE+RFC-3881 - <AuditMessage/>')


class XdsPeerSerializationTests(unittest.TestCase):
    def test_raw_xml_matches_pugixml_empty_and_escape_conventions(self):
        node = xds_peer.RawXmlNode('ds:SignedInfo')
        node.child('ds:CanonicalizationMethod', [('Algorithm', xds_peer.DEFAULT_C14N_URI)])
        node.child('ds:DigestValue', text='abc&123<>')
        self.assertEqual(
            node.render(),
            '<ds:SignedInfo>'
            f'<ds:CanonicalizationMethod Algorithm="{xds_peer.DEFAULT_C14N_URI}"/>'
            '<ds:DigestValue>abc&amp;123&lt;&gt;</ds:DigestValue>'
            '</ds:SignedInfo>',
        )

    def test_extract_element_and_multipart_preserve_binary(self):
        xml = '<soap:Envelope><soap:Body wsu:Id="b-1"><x/></soap:Body></soap:Envelope>'
        self.assertEqual(xds_peer.find_raw_element_by_wsu_id(xml, 'b-1'), '<soap:Body wsu:Id="b-1"><x/></soap:Body>')
        payload = b'\x00\x01DICM\xff\r\nend'
        ctype, packed = xds_peer.package_mtom_response(xml, [('cid-1@t', 'application/dicom', payload)], 'urn:test')
        root_out, parts = xds_peer.parse_multipart_related(ctype, packed)
        self.assertEqual(root_out, xml)
        self.assertEqual(parts['cid-1@t']['content'], payload)


class ComposeAndManifestTests(unittest.TestCase):
    def test_compose_has_no_host_ports_or_bind_mounts(self):
        text = (PEERS / 'compose.yaml').read_text(encoding='utf-8')
        self.assertNotIn('\n    ports:', text)
        self.assertIn('ihe-certs:/certs', text)
        self.assertIn('ihe-state:/peer-state', text)

    def test_manifest_registers_ihe_xds_network_in_both_lanes(self):
        manifest = json.loads((ROOT / 'validation/dcmtk/features.json').read_text(encoding='utf-8'))
        validate_manifest(manifest)
        comp = next(c for c in manifest['components'] if c['id'] == 'component.ihe_xds_network')
        self.assertEqual(comp['kind'], 'ihe-xds')
        self.assertNotIn('lanes', comp)
        ihe = next(f for f in manifest['features'] if f['id'] == 'ihe')
        self.assertIn('component.ihe_xds_network', ihe['components'])
        reqs = {r['case_id']: r for r in manifest['support_requirements'] if r['feature_id'] == 'ihe'}
        self.assertEqual(reqs['requirement.ihe.positive']['assignment_status'], 'assigned')
        self.assertEqual(reqs['requirement.ihe.negative']['assignment_status'], 'assigned')


if __name__ == '__main__':
    unittest.main()
