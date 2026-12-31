#!/usr/bin/env python3
"""pacs_ai's connector and result handler against an inference service in another process (#1323).

validation/peers/ai/ai_contract_service.py shares no code with PACS. This probe archives a source object,
starts the service, runs the hidden [ai-contract] cases of ai_tests against it, and then checks what the
service itself recorded: the request bodies, the bearer token, the polls and the cancellation, and the
UID references inside the result objects it wrote. Each Catch2 case counts only together with that
record. It then starts pacs_server with --ai-service-url and verifies end-to-end webhook callback
delivery (POST /api/v1/ai/callbacks), REST queries (cad_findings, segments, WADO-URI), and SQLite
restart persistence. Under PAC-DEC-08, ai.actual-provider is outside repository scope.
"""
import argparse
import io
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET

import pydicom
from pydicom.dataset import Dataset, FileMetaDataset

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT/'validation/dcmtk'))
sys.path.insert(0, str(ROOT/'validation/peers/http'))
from http_peer import TokenKit
from run import Validation, require

SERVICE = ROOT/'validation/peers/ai/ai_contract_service.py'
HOSTED_ISSUER, HOSTED_AUDIENCE = 'https://issuer.ai.test', 'pacs-ai'
CT_IMAGE = '1.2.840.10008.5.1.4.1.1.2'
COMPREHENSIVE_SR = '1.2.840.10008.5.1.4.1.1.88.33'
SEGMENTATION = '1.2.840.10008.5.1.4.1.1.66.4'
EXPLICIT = '1.2.840.10008.1.2.1'
CASES = {
    "a completed inference's results reach the archive tied to their source": 'ai.contract.completed',
    "a failed inference reports the service's error and no result": 'ai.contract.failed',
    'an inference that never finishes times out and is cancelled at the service': 'ai.contract.timeout-cancel',
    'a result about a study the archive does not hold is refused and leaves nothing': 'ai.contract.foreign-study',
    'a result referencing an unknown instance in an archived study is refused': 'ai.contract.bad-instance-reference',
    "a request without the service's token is refused": 'ai.contract.unauthorized',
}


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


class AiContract(Validation):
    def __init__(self, args):
        super().__init__(args)
        self.work = self.output/'work'
        (self.work/'results').mkdir(parents=True)
        (self.work/'pacs').mkdir()
        self.port = free_port()
        self.token = secrets.token_hex(16)  # made for this run; it opens nothing but the contract service
        self.requests = self.output/'service-requests.jsonl'
        self.source = self.work/'source.dcm'
        self.source_uids = None  # set by source_case; the provider cases archive nothing
        self.outcomes = {}

    def source_case(self):
        study = f'{self.run_uid}.1'
        ds = Dataset()
        ds.file_meta = FileMetaDataset()
        ds.file_meta.MediaStorageSOPClassUID, ds.file_meta.MediaStorageSOPInstanceUID = CT_IMAGE, f'{study}.1.1'
        ds.file_meta.TransferSyntaxUID = EXPLICIT
        ds.SOPClassUID, ds.SOPInstanceUID = CT_IMAGE, ds.file_meta.MediaStorageSOPInstanceUID
        ds.StudyInstanceUID, ds.SeriesInstanceUID = study, f'{study}.1'
        ds.PatientName, ds.PatientID, ds.PatientBirthDate, ds.PatientSex = 'AI^SOURCE', 'AI-CONTRACT', '19700101', 'O'
        ds.StudyDate, ds.StudyTime, ds.StudyID, ds.AccessionNumber = '20260501', '101112', 'AI', 'ACC-AI'
        ds.ReferringPhysicianName, ds.Modality, ds.SeriesNumber, ds.InstanceNumber = '', 'CT', '1', '1'
        ds.ImageType, ds.KVP = ['ORIGINAL', 'PRIMARY', 'AXIAL'], '120'
        ds.Rows, ds.Columns, ds.SamplesPerPixel, ds.PhotometricInterpretation = 4, 4, 1, 'MONOCHROME2'
        ds.BitsAllocated, ds.BitsStored, ds.HighBit, ds.PixelRepresentation = 16, 12, 11, 0
        ds.RescaleIntercept, ds.RescaleSlope = '-1024', '1'
        ds.PixelData = bytes(range(32))
        ds.is_little_endian, ds.is_implicit_VR = True, False
        ds.save_as(self.source, write_like_original=False)
        self.source_uids = dict(study=study, series=ds.SeriesInstanceUID, instance=ds.SOPInstanceUID)
        return f'CT image {ds.SOPInstanceUID} in study {study}'

    def run_contract(self):
        env = dict(os.environ, PACS_AI_SERVICE_URL=f'http://127.0.0.1:{self.port}/v1', PACS_AI_TOKEN=self.token,
                   PACS_AI_RESULTS_DIR=str(self.work/'results'), PACS_AI_SOURCE=str(self.source), PACS_AI_WORK=str(self.work/'pacs'))
        report = self.output/'ai-contract.xml'
        self.command([self.bin/'ai_tests', '[ai-contract]', '--reporter', 'console', '--reporter', f'xml::out={report}'],
                     timeout=300, env=env, allowed=tuple(range(0, 256)))
        root = ET.parse(report).getroot()
        for case in root.iter('TestCase'):
            result = case.find('OverallResult')
            failures = [' '.join((node.text or '').split()) for node in case.iter('Expression') if node.get('success') == 'false']
            self.outcomes[case.get('name')] = dict(success=result is not None and result.get('success') == 'true', failures=failures)
        unknown = sorted(set(self.outcomes)-set(CASES))
        missing = sorted(set(CASES)-set(self.outcomes))
        require(not unknown and not missing, f'ai_tests [ai-contract] ran {sorted(self.outcomes)}; missing {missing}, unexpected {unknown}')
        return f'{len(self.outcomes)} Catch2 cases ran against the service on port {self.port}'

    def logged(self):
        return [json.loads(line) for line in self.requests.read_text().splitlines()]

    def catch2(self, name):
        outcome = self.outcomes[name]
        require(outcome['success'], f'Catch2 case failed: {outcome["failures"][:3]}')

    def submissions(self, model, authorized=True):
        return [row for row in self.logged() if row['method'] == 'POST' and row['path'] == '/v1/inference'
                and isinstance(row['body'], dict) and row['body'].get('model_id') == model and row['authorized'] is authorized]

    def expected_body(self, model):
        source = pydicom.dcmread(self.source)
        return dict(study_instance_uid=self.source_uids['study'], series_instance_uid=self.source_uids['series'], model_id=model,
                    priority=0, parameters=dict(threshold='0.5'),
                    metadata=dict(patient_id=source.PatientID, patient_name=str(source.PatientName),
                                  source_sop_class=CT_IMAGE, source_sop_instance=self.source_uids['instance']))

    def references(self, ds):
        """Study, series and instance UIDs a result object says it was made from."""
        if ds.SOPClassUID == COMPREHENSIVE_SR:
            item = ds.CurrentRequestedProcedureEvidenceSequence[0]
            study, series = item.StudyInstanceUID, item.ReferencedSeriesSequence[0]
        else:
            study, series = ds.StudyInstanceUID, ds.ReferencedSeriesSequence[0]
        return study, series.SeriesInstanceUID, series.ReferencedSOPSequence[0].ReferencedSOPInstanceUID

    def completed_case(self):
        self.catch2("a completed inference's results reach the archive tied to their source")
        rows = self.submissions('chest-cad')
        require(len(rows) == 1 and rows[0]['status'] == 201, f'{len(rows)} authorized chest-cad submissions logged')
        require(rows[0]['body'] == self.expected_body('chest-cad'), f'the service received {rows[0]["body"]}')
        job = rows[0]['reply']['job_id']
        polls = [row for row in self.logged() if row['path'] == f'/v1/inference/{job}' and row['method'] == 'GET']
        require([row['reply']['status'] for row in polls] == ['running', 'completed'], f'polls: {[row["reply"]["status"] for row in polls]}')
        produced = polls[-1]['reply']['result_uids']
        expected = (self.source_uids['study'], self.source_uids['series'], self.source_uids['instance'])
        classes = []
        for uid in produced:
            ds = pydicom.dcmread(self.work/'results'/f'{uid}.dcm')
            require(ds.StudyInstanceUID == self.source_uids['study'], f'{uid} is in study {ds.StudyInstanceUID}')
            require(self.references(ds) == expected, f'{uid} refers to {self.references(ds)}')
            classes.append(ds.SOPClassUID)
        require(sorted(classes) == sorted([COMPREHENSIVE_SR, SEGMENTATION]), f'result classes {classes}')
        return f'job {job}: the service got the request as sent, answered running then completed, and both results refer to the source'

    def failed_case(self):
        self.catch2("a failed inference reports the service's error and no result")
        rows = self.submissions('always-fails')
        require(len(rows) == 1 and rows[0]['status'] == 201, f'{len(rows)} always-fails submissions logged')
        job = rows[0]['reply']['job_id']
        last = [row for row in self.logged() if row['path'] == f'/v1/inference/{job}'][-1]
        require(last['reply']['status'] == 'failed' and last['reply']['result_uids'] == [], f'last answer {last["reply"]}')
        return f'job {job} failed at the service with "{last["reply"]["error_message"]}", as the connector reported'

    def timeout_case(self):
        self.catch2('an inference that never finishes times out and is cancelled at the service')
        rows = self.submissions('never-finishes')
        require(len(rows) == 1, f'{len(rows)} never-finishes submissions logged')
        job = rows[0]['reply']['job_id']
        calls = [row for row in self.logged() if row['path'] == f'/v1/inference/{job}']
        polls = [row for row in calls if row['method'] == 'GET']
        deletes = [row for row in calls if row['method'] == 'DELETE']
        require(polls and all(row['reply']['status'] == 'running' for row in polls), 'the job was not running at every poll')
        require(len(deletes) == 1 and deletes[0]['authorized'] and deletes[0]['reply']['status'] == 'cancelled',
                f'cancellation at the service: {deletes}')
        return f'{len(polls)} polls saw it running; the timed-out job was cancelled at the service with one DELETE'

    def foreign_case(self):
        self.catch2('a result about a study the archive does not hold is refused and leaves nothing')
        rows = self.submissions('bad-reference')
        require(len(rows) == 1, f'{len(rows)} bad-reference submissions logged')
        job = rows[0]['reply']['job_id']
        last = [row for row in self.logged() if row['path'] == f'/v1/inference/{job}'][-1]
        (uid,) = last['reply']['result_uids']
        ds = pydicom.dcmread(self.work/'results'/f'{uid}.dcm')
        require(ds.StudyInstanceUID != self.source_uids['study'], 'the foreign result names the source study')
        archived = [path.name for path in (self.work/'pacs'/'archive').rglob('*') if path.is_file() and uid in path.name]
        require(not archived, f'the refused result is in the archive: {archived}')
        return f'result {uid} names study {ds.StudyInstanceUID}; refused, and no file of it is in the archive'

    def bad_instance_case(self):
        self.catch2('a result referencing an unknown instance in an archived study is refused')
        rows = self.submissions('bad-instance-reference')
        require(len(rows) == 1, f'{len(rows)} bad-instance-reference submissions logged')
        job = rows[0]['reply']['job_id']
        last = [row for row in self.logged() if row['path'] == f'/v1/inference/{job}'][-1]
        (uid,) = last['reply']['result_uids']
        ds = pydicom.dcmread(self.work/'results'/f'{uid}.dcm')
        study, series, instance = self.references(ds)
        require(study == self.source_uids['study'] and series == self.source_uids['series'],
                f'expected source study/series, got {(study, series)}')
        require(instance != self.source_uids['instance'], 'expected unknown instance UID')
        archived = [path.name for path in (self.work/'pacs'/'archive').rglob('*') if path.is_file() and uid in path.name]
        require(not archived, f'the refused result is in the archive: {archived}')
        return f'result {uid} names unknown instance {instance}; refused with nothing archived'

    def unauthorized_case(self):
        self.catch2("a request without the service's token is refused")
        refused = self.submissions('chest-cad', authorized=False)
        require(len(refused) == 1 and refused[0]['status'] == 401, f'unauthorized submissions: {refused}')
        without = [row for row in self.logged() if not row['authorized'] and row['path'] != '/v1/health']
        require(without == refused, f'requests without the token: {[(row["method"], row["path"]) for row in without]}')
        return 'the one submission without the token was answered 401; every other request carried it'

    @staticmethod
    def wait_port(port):
        for _ in range(100):
            try:
                with socket.create_connection(('127.0.0.1', port), .1):
                    return
            except OSError:
                time.sleep(.1)
        raise ValueError(f'nothing listens on port {port}')

    @staticmethod
    def http(method, url, body=None, headers=None, timeout=30):
        request = urllib.request.Request(url, method=method, data=body)
        for key, value in (headers or {}).items():
            request.add_header(key, value)
        try:
            with urllib.request.urlopen(request, timeout=timeout) as reply:
                return reply.status, reply.read()
        except urllib.error.HTTPError as error:
            return error.code, error.read()

    def hosted_api(self, port, token, method, path, document=None):
        body = json.dumps(document).encode() if document is not None else None
        headers = {'Authorization': f'Bearer {token}'}
        if body is not None:
            headers['Content-Type'] = 'application/json'
        status, data = self.http(method, f'http://127.0.0.1:{port}/api/v1{path}', body, headers)
        try:
            return status, json.loads(data) if data else None
        except ValueError:
            return status, data.decode(errors='replace')

    def run_hosted_cases(self):
        hosted_work = self.work/'hosted'
        (hosted_work/'results').mkdir(parents=True)
        (hosted_work/'pacs').mkdir()
        hosted_ai_port = free_port()
        pacs_dimse = free_port()
        pacs_http = free_port()
        hosted_token = secrets.token_hex(16)
        hosted_requests = self.output/'hosted-service-requests.jsonl'

        kit = TokenKit(self.private/'keys')
        jwks = self.private/'hosted-jwks.json'
        jwks.write_text(json.dumps(kit.jwks()))
        now = int(time.time())
        api_token = kit.token(dict(iss=HOSTED_ISSUER, aud=HOSTED_AUDIENCE, sub='ai-host', iat=now, nbf=now-5,
                                   exp=now+3600, scope='pacs.admin pacs.write pacs.read dicomweb.read dicomweb.search'))
        cb_token = kit.token(dict(iss=HOSTED_ISSUER, aud=HOSTED_AUDIENCE, sub='ai-callback', iat=now, nbf=now-5,
                                  exp=now+3600, scope='pacs.write'))

        pacs_args = [
            self.bin/'pacs_server', '--port', pacs_dimse, '--ae-title', 'PACS_AI_HOST',
            '--storage-dir', hosted_work/'pacs'/'archive', '--db-path', hosted_work/'pacs'/'index.db',
            '--http-port', pacs_http, '--http-rest-api',
            '--oauth2-issuer', HOSTED_ISSUER, '--oauth2-audience', HOSTED_AUDIENCE, '--oauth2-jwks', jwks,
            '--ai-service-url', f'http://127.0.0.1:{hosted_ai_port}/v1',
            '--ai-service-token', hosted_token,
        ]
        ai_args = ['python3', SERVICE, '--port', hosted_ai_port, '--results-dir', hosted_work/'results',
                   '--log', hosted_requests, '--token', hosted_token, '--callback-token', cb_token]
        state = {}

        def callback_and_ingest():
            self.command(['storescu', '-aet', 'AI_SCU', '-aec', 'PACS_AI_HOST', '127.0.0.1', pacs_dimse, self.source],
                         timeout=60)
            st, ai_stat = self.hosted_api(pacs_http, api_token, 'GET', '/ai/status')
            require(
                st == 200
                and ai_stat.get('connector_initialized') is True
                and ai_stat.get('connector_healthy') is True
                and ai_stat.get('result_handler_available') is True,
                f'/ai/status: {st} {ai_stat}')
            st, models = self.hosted_api(pacs_http, api_token, 'GET', '/ai/models')
            require(st == 200 and any(m.get('model_id') == 'chest-cad' for m in models.get('models', [])),
                    f'/ai/models: {st} {models}')
            st, created = self.hosted_api(pacs_http, api_token, 'POST', '/ai/inference', dict(
                study_instance_uid=self.source_uids['study'],
                series_instance_uid=self.source_uids['series'],
                model_id='chest-cad'))
            require(st == 201 and '/api/v1/ai/callbacks' in created.get('callback_url', ''),
                    f'/ai/inference: {st} {created}')
            job_id = created['job_id']

            deadline = time.monotonic() + 30
            cb_row = None
            while time.monotonic() < deadline:
                if hosted_requests.exists():
                    rows = [json.loads(line) for line in hosted_requests.read_text().splitlines() if line]
                    matches = [r for r in rows if r.get('method') == 'CALLBACK_POST'
                               and isinstance(r.get('body'), dict) and r['body'].get('job_id') == job_id]
                    if matches:
                        cb_row = matches[-1]
                        break
                time.sleep(0.1)
            require(cb_row is not None, f'no CALLBACK_POST logged for job {job_id}')
            require(cb_row['status'] == 200 and cb_row['reply'].get('errors') == [],
                    f'callback failed: {cb_row}')
            require(sorted(cb_row['reply'].get('ingested_uids', [])) == sorted(cb_row['body'].get('result_uids', [])),
                    f'ingested mismatch: {cb_row["reply"]}')

            st, listed = self.hosted_api(
                pacs_http, api_token, 'GET',
                f'/ai/results?study_uid={urllib.parse.quote(self.source_uids["study"])}')
            require(st == 200 and listed.get('total') == 2, f'/ai/results: {st} {listed}')
            by_type = {item['type']: item for item in listed['results']}
            require('SR' in by_type and 'SEG' in by_type, f'missing SR/SEG: {listed}')
            sr_uid = by_type['SR']['sop_instance_uid']
            seg_uid = by_type['SEG']['sop_instance_uid']

            st, sr_detail = self.hosted_api(pacs_http, api_token, 'GET', f'/ai/results/{sr_uid}')
            require(st == 200 and any('nodule, 6 mm' in (f.get('measurement') or '')
                                      for f in sr_detail.get('cad_findings', [])),
                    f'SR detail: {st} {sr_detail}')
            st, seg_detail = self.hosted_api(pacs_http, api_token, 'GET', f'/ai/results/{seg_uid}')
            require(st == 200 and any(s.get('segment_label') == 'nodule'
                                      for s in seg_detail.get('segments', [])),
                    f'SEG detail: {st} {seg_detail}')

            for item in (sr_detail, seg_detail):
                query = urllib.parse.urlencode(dict(
                    requestType='WADO', studyUID=self.source_uids['study'],
                    seriesUID=item['series_instance_uid'], objectUID=item['sop_instance_uid'],
                    contentType='application/dicom'))
                w_st, w_data = self.http(
                    'GET', f'http://127.0.0.1:{pacs_http}/wado?{query}',
                    headers={'Authorization': f'Bearer {api_token}', 'Accept': 'application/dicom'})
                require(w_st == 200, f'WADO-URI {item["sop_instance_uid"]} answered {w_st}')
                ds = pydicom.dcmread(io.BytesIO(w_data))
                require(ds.SOPInstanceUID == item['sop_instance_uid'], 'WADO-URI UID mismatch')

            state.update(sr_uid=sr_uid, seg_uid=seg_uid)
            return f'job {job_id}: webhook callback ingested SR {sr_uid} and SEG {seg_uid} with WADO-URI retrieval'

        def restart_persistence():
            st, listed = self.hosted_api(
                pacs_http, api_token, 'GET',
                f'/ai/results?study_uid={urllib.parse.quote(self.source_uids["study"])}')
            require(st == 200 and listed.get('total') == 2, f'after restart /ai/results: {st} {listed}')
            st, sr_detail = self.hosted_api(pacs_http, api_token, 'GET', f'/ai/results/{state["sr_uid"]}')
            require(st == 200 and sr_detail.get('source_reference', {}).get('study_instance_uid') == self.source_uids['study'],
                    f'after restart SR detail: {st} {sr_detail}')
            require(any('nodule, 6 mm' in (f.get('measurement') or '') for f in sr_detail.get('cad_findings', [])),
                    f'after restart cad_findings missing: {sr_detail}')
            st, seg_detail = self.hosted_api(pacs_http, api_token, 'GET', f'/ai/results/{state["seg_uid"]}')
            require(st == 200 and seg_detail.get('source_reference', {}).get('study_instance_uid') == self.source_uids['study'],
                    f'after restart SEG detail: {st} {seg_detail}')
            require(any(s.get('segment_label') == 'nodule' for s in seg_detail.get('segments', [])),
                    f'after restart segments missing: {seg_detail}')
            return f'persisted SR {state["sr_uid"]} and SEG {state["seg_uid"]} with source links after pacs_server restart'

        with self.server(ai_args, hosted_ai_port, log_name='server-ai-hosted'):
            with self.server(pacs_args, pacs_dimse, log_name='server-pacs-ai-1'):
                self.wait_port(pacs_http)
                self.case('ai.hosted.callback-and-ingest', callback_and_ingest, requires=['ai.source'])
            with self.server(pacs_args, pacs_dimse, log_name='server-pacs-ai-2'):
                self.wait_port(pacs_http)
                self.case('ai.hosted.restart-persistence', restart_persistence,
                          requires=['ai.hosted.callback-and-ingest'])

    def run_contract_cases(self):
        self.case('ai.source', self.source_case, phase='fixture_preparation')
        args = ['python3', SERVICE, '--port', self.port, '--results-dir', self.work/'results', '--log', self.requests,
                '--token', self.token]
        with self.server(args, self.port, log_name='server-ai-contract'):
            self.case('ai.contract.run', self.run_contract, requires=['ai.source'], phase='prerequisite')
        run = ['ai.contract.run']
        self.case('ai.contract.completed', self.completed_case, requires=run)
        self.case('ai.contract.failed', self.failed_case, requires=run)
        self.case('ai.contract.timeout-cancel', self.timeout_case, requires=run)
        self.case('ai.contract.foreign-study', self.foreign_case, requires=run)
        self.case('ai.contract.bad-instance-reference', self.bad_instance_case, requires=run)
        self.case('ai.contract.unauthorized', self.unauthorized_case, requires=run)
        self.run_hosted_cases()

    def run_all(self):
        self.run_contract_cases()
        shutil.rmtree(self.private, ignore_errors=True)
        counts = {status: sum(1 for row in self.results if row['status'] == status) for status in ('passed', 'failed', 'blocked')}
        (self.output/'ai-summary.json').write_text(json.dumps(dict(
            counts=counts, port=self.port, source=self.source_uids,
            failures=[dict(id=row['id'], detail=row['detail']) for row in self.results if row['status'] == 'failed'],
            blocked=[dict(id=row['id'], detail=row['detail']) for row in self.results if row['status'] == 'blocked']), indent=1)+'\n')
        print(json.dumps(counts))
        return int(counts['failed'] > 0 or counts['blocked'] > 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True)
    parser.add_argument('--build-dir', default='/workspace/build')
    parser.add_argument('--source-revision', required=True)
    parser.add_argument('--source-digest', required=True)
    args = parser.parse_args()
    args.profile = 'uncompressed'
    return AiContract(args).run_all()


if __name__ == '__main__':
    raise SystemExit(main())
