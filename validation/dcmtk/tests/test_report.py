import copy
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0,str(ROOT/'validation/dcmtk'))
from report import (
    aggregate_workflow_evidence,
    evaluate,
    evaluate_reproducibility,
    junit_counts,
    load_evidence_items,
    save_summary,
    save_workflow_manifest,
    validate_evidence_manifest,
    validate_manifest,
    write_junit,
)
from inventory import attach_results, build_inventory, tracks_cases


class GateTests(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads((ROOT/'validation/dcmtk/features.json').read_text())
        self.provenance = dict(source_revision='revision',source_digest='contents',
                               peer_revision='peer',manifest_digest='manifest')
        self.reports = []
        for profile in self.manifest['profiles']:
            ids = list(self.manifest['interop_cases'])
            if profile=='uncompressed': ids += [c['id'] for c in self.manifest['components']]
            self.reports.append(self.provenance | dict(profile=profile,cases=[
                dict(id=i,status='passed',tests=1,failed=0,skipped=0) for i in ids]))
        # Synthetic, fully executed inventory for the report-contract tests.
        all_tests, selections, registered = {}, {}, []
        for spec in self.manifest['components']:
            if not tracks_cases(spec):
                continue
            record = dict(name=spec['id'],tags=[],source='synthetic',line='1')
            selections[spec['id']] = [record]
            if 'binary' in spec:
                all_tests.setdefault(spec['binary'],[]).append(record)
                registered.append(dict(name=spec['id'],command=[spec['binary'],spec['id']]))
            else:
                registered.append(dict(name=spec['id'],command=['synthetic-tool']))
        inventory = build_inventory(self.manifest,dict(tests=registered),all_tests,selections,{})
        self.reports[0]['test_inventory'] = inventory
        for result in self.reports[0]['cases']:
            if result['id'] in selections:
                records = [dict(r,status='passed') for r in selections[result['id']]]
                result['case_results'] = attach_results(inventory,result['id'],records)

    def evaluate(self):
        return evaluate(self.manifest,self.reports,self.provenance)

    def test_repository_manifest_maps_every_case(self):
        validate_manifest(self.manifest)

    def test_all_green_components_do_not_hide_coverage_gaps(self):
        result = self.evaluate()
        self.assertEqual(result['status'],'failed')
        self.assertTrue(result['coverage_gaps'])
        self.assertFalse(result['validation_errors'])

    def test_complete_evidence_can_pass_when_requirements_have_no_gaps(self):
        for feature in self.manifest['features']:
            feature['gaps'] = []
            if not feature['components'] and not feature['interop']:
                feature['components'] = ['component.core_tests']
        self.assertEqual(self.evaluate()['status'],'passed')

    def test_missing_profile_fails(self):
        self.reports.pop()
        self.assertTrue(any('missing profile' in e for e in self.evaluate()['validation_errors']))

    def test_missing_case_fails(self):
        self.reports[0]['cases'].pop()
        self.assertTrue(any('missing component.' in e for e in self.evaluate()['validation_errors']))

    def test_binary_success_without_individual_results_fails(self):
        for result in self.reports[0]['cases']:
            result.pop('case_results',None)
        self.assertTrue(any('individual execution' in error for error in self.evaluate()['validation_errors']))

    def test_missing_inventory_fails_even_when_all_component_counts_pass(self):
        del self.reports[0]['test_inventory']
        self.assertTrue(any('individual test inventory' in error for error in self.evaluate()['validation_errors']))

    def test_zero_tests_skips_failures_and_unknown_states_fail(self):
        original = copy.deepcopy(self.reports[0]['cases'][0])
        for mutation in [dict(tests=0),dict(tests=True),dict(tests='1'),dict(skipped=1),dict(failed=1),
                         dict(status='skipped'),dict(status='not-run'),dict(status='failed')]:
            with self.subTest(mutation=mutation):
                self.reports[0]['cases'][0] = original | mutation
                self.assertTrue(self.evaluate()['validation_errors'])

    def test_source_or_manifest_mismatch_fails(self):
        for key in self.provenance:
            with self.subTest(key=key):
                saved=self.reports[0][key]
                self.reports[0][key]='different'
                self.assertTrue(any('mismatched '+key in e for e in self.evaluate()['validation_errors']))
                self.reports[0][key]=saved

    def test_duplicate_profiles_and_cases_fail(self):
        self.reports.append(copy.deepcopy(self.reports[0]))
        self.reports[0]['cases'].append(copy.deepcopy(self.reports[0]['cases'][0]))
        self.assertGreaterEqual(len(self.evaluate()['validation_errors']),2)

    def test_unknown_manifest_reference_rejected(self):
        self.manifest['features'][0]['components'].append('unknown')
        with self.assertRaises(ValueError): validate_manifest(self.manifest)

    def test_malformed_evidence_still_produces_failure_summary(self):
        self.reports += [None, {'profile': []}]
        self.reports[0]['cases'] = 'not a list'
        self.reports[1]['cases'].append(None)
        result = self.evaluate()
        self.assertEqual(result['status'], 'failed')
        self.assertGreaterEqual(len(result['validation_errors']), 4)

    def test_unmapped_case_rejected(self):
        self.manifest['interop_cases'].append('unmapped')
        with self.assertRaises(ValueError): validate_manifest(self.manifest)

    def test_junit_requires_real_cases_and_counts_nested_failures_skips(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'x.xml'
            p.write_text('<testsuite tests="100"/>')
            with self.assertRaises(ValueError): junit_counts(p)
            p.write_text('<testsuites><testsuite><testcase/><testcase><failure/></testcase>'
                         '<testcase><skipped/></testcase></testsuite></testsuites>')
            self.assertEqual(junit_counts(p),dict(tests=3,failed=1,skipped=1))

    def test_incomplete_is_a_junit_failure_not_a_skip(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'x.xml'
            write_junit(p,[dict(id='missing',status='incomplete',detail='No external peer')])
            self.assertEqual(junit_counts(p),dict(tests=1,failed=1,skipped=0))


class LaneTests(unittest.TestCase):
    """#1328 step 3: a pr-lane run certifies its selected cases only; the full lane keeps every requirement."""

    # The same complete evidence as GateTests, without running GateTests' cases again.
    setUp = GateTests.setUp
    evaluate = GateTests.evaluate

    def with_synthetic_provider_component(self):
        """Inject a full-only provider component to exercise lane exclusion and validation contracts."""
        comp_id = 'component.synthetic_provider'
        if not any(c['id'] == comp_id for c in self.manifest['components']):
            self.manifest['components'].append(dict(
                id=comp_id,
                kind='synthetic-provider',
                args=[],
                timeout_seconds=300,
                lanes=['full'],
                lane_exclusion=dict(
                    category='provider',
                    reason='Synthetic provider endpoint and account required for lane policy testing.')))
            ai = next(f for f in self.manifest['features'] if f['id'] == 'ai')
            ai['components'].append(comp_id)
            for report in self.reports:
                if report['profile'] == 'uncompressed':
                    report['cases'].append(dict(id=comp_id, status='passed', tests=1, failed=0, skipped=0))
        return comp_id

    def pr_lane(self):
        """Turn the complete evidence of setUp into what a pr-lane run records."""
        outside = [c['id'] for c in self.manifest['components'] if 'pr' not in c.get('lanes', self.manifest['lanes'])]
        self.provenance['lane'] = 'pr'
        for report in self.reports:
            report['lane'] = 'pr'
            report['cases'] = [case for case in report['cases'] if case['id'] not in outside]
        return outside

    def test_repository_manifest_has_no_retired_ai_provider_or_pr_exclusions(self):
        self.assertEqual(set(self.manifest['lanes']), {'full', 'pr'})
        outside = [c for c in self.manifest['components'] if 'pr' not in c.get('lanes', self.manifest['lanes'])]
        self.assertEqual(outside, [])
        self.assertFalse(any(c['id'] == 'component.ai_provider' for c in self.manifest['components']))
        ai = next(f for f in self.manifest['features'] if f['id'] == 'ai')
        self.assertNotIn('component.ai_provider', ai['components'])

    def test_pr_lane_passes_its_cases_without_certifying_completeness(self):
        comp_id = self.with_synthetic_provider_component()
        outside = self.pr_lane()
        result = self.evaluate()
        self.assertEqual(result['status'], 'passed')
        self.assertFalse(result['validation_errors'])
        self.assertFalse(result['certifies_completeness'])
        self.assertTrue(result['coverage_gaps'])
        self.assertEqual([c['id'] for c in result['outside_lane']], outside)
        ai = next(f for f in result['features'] if f['id'] == 'ai')
        self.assertEqual((ai['status'], ai['outside_lane']), ('incomplete', [comp_id]))

    def test_pr_lane_fails_on_any_selected_case_that_did_not_pass(self):
        self.pr_lane()
        cases = self.reports[0]['cases']
        original = copy.deepcopy(cases)
        index = next(i for i, case in enumerate(cases) if case['id'] == 'component.ai_contract')
        for position in (0, index):
            for mutation in [dict(failed=1), dict(skipped=1), dict(status='blocked', tests=0), dict(status='failed')]:
                with self.subTest(case=cases[position]['id'], mutation=mutation):
                    cases[position] = original[position] | mutation
                    self.assertEqual(self.evaluate()['status'], 'failed')
                    cases[position] = copy.deepcopy(original[position])
        del cases[index]
        self.assertIn('uncompressed: missing component.ai_contract', self.evaluate()['validation_errors'])

    def test_pr_lane_fails_when_a_left_out_component_reports_a_failure(self):
        comp_id = self.with_synthetic_provider_component()
        self.pr_lane()
        self.reports[0]['cases'].append(dict(id=comp_id, status='failed', tests=1, failed=1, skipped=0))
        self.assertIn(f'uncompressed: additional failure {comp_id}', self.evaluate()['validation_errors'])

    def test_full_lane_requires_what_the_pr_lane_leaves_out(self):
        comp_id = self.with_synthetic_provider_component()
        self.provenance['lane'] = 'full'
        for report in self.reports:
            report['lane'] = 'full'
        self.reports[0]['cases'] = [case for case in self.reports[0]['cases'] if case['id'] != comp_id]
        result = self.evaluate()
        self.assertEqual(result['status'], 'failed')
        self.assertTrue(result['certifies_completeness'])
        self.assertIn(f'uncompressed: missing {comp_id}', result['validation_errors'])

    def test_a_report_from_another_lane_or_an_unknown_lane_fails(self):
        self.pr_lane()
        self.reports[1]['lane'] = 'full'
        self.assertTrue(any(error.endswith('mismatched lane') for error in self.evaluate()['validation_errors']))
        self.provenance['lane'] = 'nightly'
        for report in self.reports:
            report['lane'] = 'nightly'
        result = self.evaluate()
        self.assertEqual(result['status'], 'failed')
        self.assertIn('unknown lane: nightly', result['validation_errors'])

    def test_manifest_rejects_a_lane_exclusion_it_cannot_justify(self):
        comp_id = self.with_synthetic_provider_component()
        for mutation in [dict(lanes=['pr']), dict(lanes=[]), dict(lanes=['full', 'full']), dict(lanes=['full', 'nightly']),
                         dict(lane_exclusion=dict(category='convenience', reason='slow')),
                         dict(lane_exclusion=dict(category='provider', reason='')), dict(lane_exclusion=None)]:
            with self.subTest(mutation=mutation):
                manifest = copy.deepcopy(self.manifest)
                target = next(c for c in manifest['components'] if c['id'] == comp_id)
                target.update(mutation)
                if target['lane_exclusion'] is None:
                    del target['lane_exclusion']
                with self.assertRaises(ValueError):
                    validate_manifest(manifest)
        manifest = copy.deepcopy(self.manifest)
        manifest['components'][0]['lane_exclusion'] = dict(category='provider', reason='no lanes declared')
        with self.assertRaises(ValueError):
            validate_manifest(manifest)
        manifest['components'][0]['lanes'] = sorted(manifest['lanes'])
        with self.assertRaises(ValueError):
            validate_manifest(manifest)
        manifest = copy.deepcopy(self.manifest)
        del manifest['lanes']['full']
        with self.assertRaises(ValueError):
            validate_manifest(manifest)

    def test_summary_names_the_lane_and_what_it_does_not_certify(self):
        comp_id = self.with_synthetic_provider_component()
        with tempfile.TemporaryDirectory() as directory:
            save_summary(directory, self.evaluate())
            self.assertTrue((Path(directory)/'summary.txt').read_text().startswith('PACS full validation: FAILED\n'))
        self.pr_lane()
        summary = self.evaluate()
        with tempfile.TemporaryDirectory() as directory:
            save_summary(directory, summary)
            text = (Path(directory)/'summary.txt').read_text()
        self.assertTrue(text.startswith(
            'PACS validation, lane pr: PASSED\nCompleteness: not certified by this lane; the full lane judges it '
            f'(coverage gaps: {len(summary["coverage_gaps"])}; required components outside this lane: 1).\n'))
        self.assertIn(f'\n{comp_id} (lanes: full; provider): ', text)


class TopologyTests(unittest.TestCase):
    def test_no_host_ports_or_host_bind_mounts(self):
        spec=importlib.util.spec_from_file_location('driver',ROOT/'scripts/run_dcmtk_validation.py')
        module=importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        config=module.compose_config('peer','runner','uncompressed')
        self.assertEqual(len(config['services']),6)
        for service in config['services'].values():
            self.assertNotIn('ports',service)
            for mount in service.get('volumes',[]):
                self.assertIn(mount.split(':')[0],config['volumes'])
        self.assertEqual(config['services']['pacs-server']['environment']['GENERATE_TEST_DATA'],'false')
        self.assertIn('healthcheck',config['services']['test-client'])

    def test_driver_preserves_spawn_exit_and_timeout_records(self):
        spec=importlib.util.spec_from_file_location('driver',ROOT/'scripts/run_dcmtk_validation.py')
        module=importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        with tempfile.TemporaryDirectory() as directory:
            driver=module.Driver.__new__(module.Driver)
            driver.output=Path(directory)
            with self.assertRaises(OSError):
                driver.command(['/pacs-does-not-exist-1311'],'missing.log')
            with self.assertRaises(RuntimeError):
                driver.command([sys.executable,'-c','raise SystemExit(7)'],'exit.log')
            with self.assertRaises(RuntimeError):
                driver.command([sys.executable,'-c','import time; time.sleep(30)'],'timeout.log',timeout=.05)
            events=[json.loads(line) for line in (driver.output/'commands.jsonl').read_text().splitlines()]
            self.assertEqual([event['outcome'] for event in events],['spawn_error','exited','timeout'])
            self.assertEqual(events[1]['returncode'],7)
            self.assertEqual(events[2]['reported_exit_code'],124)


class CrossWorkflowEvidenceTests(unittest.TestCase):
    SHA = 'a1b2c3d4e5f60123456789abcdef0123456789ab'
    SRC_DIGEST = 'src-digest-1'
    MAN_DIGEST = 'manifest-digest-1'
    PEER_REV = '104bdd2851e349e7ca7c21011f764a699f5a4232'

    def setUp(self):
        self.manifest = json.loads((ROOT/'validation/dcmtk/evidence_manifest.json').read_text(encoding='utf-8'))
        self.provenance = dict(
            source_revision=self.SHA,
            source_digest=self.SRC_DIGEST,
            manifest_digest=self.MAN_DIGEST,
            peer_revision=self.PEER_REV,
        )

    def _make_payload(self, spec):
        kind = spec['kind']
        eid = spec['id']
        if kind == 'dcmtk-validation':
            lane = spec.get('required_lane', 'pr')
            complete = bool(spec.get('require_complete', False))
            return dict(
                schema_version=1,
                status='passed',
                lane=lane,
                certifies_completeness=complete,
                provenance=dict(
                    source_revision=self.SHA,
                    source_digest=self.SRC_DIGEST,
                    manifest_digest=self.MAN_DIGEST,
                    peer_revision=self.PEER_REV,
                ),
                features=[dict(id='core', status='passed')],
                validation_errors=[],
                coverage_gaps=[],
            )
        if kind == 'fuzz_campaign':
            return dict(
                schema_version=1,
                kind='fuzz_campaign',
                source_revision=self.SHA,
                seed_corpus_digest='seed-digest-1',
                status='passed',
                tests=6,
                failed=0,
                skipped=0,
                errors=[],
            )
        if kind == 'cloud-sdk':
            phase = (spec.get('expected_fields') or {}).get('phase', 'phase1-emulators')
            return dict(
                schema_version=1,
                issue=1324,
                phase=phase,
                source_revision=self.SHA,
                source_digest=self.SRC_DIGEST,
                manifest_digest=self.MAN_DIGEST,
                peers=dict(s3='versity', azure='azurite'),
                checks=dict(sdk_test_suite=dict(returncode=0, tests=4, failed=0, skipped=0)),
                verified_objects=[dict(key='obj1')],
                status='passed',
            )
        if kind == 'source-install':
            exp = spec.get('expected_fields') or {}
            return dict(
                schema_version=1,
                kind='source-install',
                source_revision=self.SHA,
                os=exp.get('os', 'Linux'),
                arch=exp.get('arch', 'x86_64'),
                cc=exp.get('cc', 'gcc'),
                cxx='g++',
                build_type='Release',
                pacs_cmake_args=exp.get('pacs_cmake_args', []),
                consumer_exit_code=0,
                status='passed',
            )
        if kind == 'cpp20-modules':
            exp = spec.get('expected_fields') or {}
            return dict(
                schema_version=1,
                kind='cpp20-modules',
                source_revision=self.SHA,
                os=exp.get('os', 'Linux'),
                arch=exp.get('arch', 'x86_64'),
                compiler=exp.get('compiler', 'clang-18'),
                module_example_ok=True,
                module_example_dcm_ok=True,
                ctest_modules_ok=True,
                status='passed',
            )
        if kind == 'build-options':
            return dict(
                schema_version=1,
                kind='build-options',
                source_revision=self.SHA,
                os='Linux',
                arch='x86_64',
                profiles={'minimal-storage': dict(status='passed')},
                discovery_diff=dict(checked=True, passed=True, errors=[]),
                negative_contracts=[dict(id='release_mock_s3', passed=True)],
                status='passed',
            )
        if kind == 'native-cli-peer':
            exp = spec.get('expected_fields') or {}
            props = {
                'os': exp.get('platform_properties.os', 'Linux'),
                'machine': exp.get('platform_properties.machine', 'x86_64'),
                'peer_mode': exp.get('platform_properties.peer_mode', 'dcmtk-docker'),
                'peer_revision': self.PEER_REV,
            }
            return dict(
                schema_version=1,
                kind='native-cli-peer',
                source_revision=self.SHA,
                platform_properties=props,
                cases=[dict(id='echo_scu', passed=True)],
                error='',
                status='passed',
            )
        raise AssertionError(f'unhandled kind in test: {eid} ({kind})')

    def _build_items(self, include_optional=False):
        items = []
        for idx, spec in enumerate(self.manifest['entries']):
            if not include_optional and not spec.get('required', True):
                continue
            items.append(dict(
                id=spec['id'],
                conclusion='success',
                run_id=f'run-{idx}',
                run_attempt=1,
                job=spec['id'],
                payload=self._make_payload(spec),
            ))
        return items

    def test_repository_evidence_manifest_is_valid_and_workflows_exist(self):
        validate_evidence_manifest(self.manifest)
        for entry in self.manifest['entries']:
            self.assertTrue((ROOT / entry['workflow']).is_file(), f'missing workflow {entry["workflow"]}')

    def test_required_entries_pass_with_explicit_optional_gaps(self):
        result = aggregate_workflow_evidence(self.manifest, self._build_items(include_optional=False), self.provenance)
        self.assertEqual(result['status'], 'passed')
        self.assertFalse(result['certifies_completeness'])
        self.assertEqual(result['summary']['passed'], 15)
        self.assertEqual(result['summary']['incomplete'], 2)
        self.assertEqual(len(result['coverage_gaps']), 2)
        self.assertFalse(result['validation_errors'])

        strict = aggregate_workflow_evidence(
            self.manifest, self._build_items(include_optional=False), self.provenance, certify_completeness=True
        )
        self.assertEqual(strict['status'], 'failed')

    def test_all_entries_passing_certifies_completeness(self):
        result = aggregate_workflow_evidence(
            self.manifest, self._build_items(include_optional=True), self.provenance, certify_completeness=True
        )
        self.assertEqual(result['status'], 'passed')
        self.assertTrue(result['certifies_completeness'])
        self.assertEqual(result['summary']['passed'], 17)
        self.assertFalse(result['coverage_gaps'])

    def test_rejects_mismatched_sha_digest_peer_or_duplicate_and_retries(self):
        items = self._build_items()
        items[1]['payload']['source_revision'] = 'deadbeef'
        res_sha = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_sha['status'], 'failed')
        self.assertTrue(any('mismatched source_revision' in e for e in res_sha['validation_errors']))

        items = self._build_items()
        items[0]['payload']['provenance']['manifest_digest'] = 'wrong-manifest'
        res_dig = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_dig['status'], 'failed')
        self.assertTrue(any('mismatched manifest_digest' in e for e in res_dig['validation_errors']))

        items = self._build_items()
        items[0]['payload']['provenance']['peer_revision'] = 'wrong-peer'
        res_peer = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_peer['status'], 'failed')
        self.assertTrue(any('mismatched peer_revision' in e for e in res_peer['validation_errors']))

        items = self._build_items()
        items[3]['run_attempt'] = 2
        res_retry = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_retry['status'], 'failed')
        self.assertTrue(any('run_attempt is 2' in e for e in res_retry['validation_errors']))

        items = self._build_items()
        items.append(copy.deepcopy(items[3]))
        res_dup = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_dup['status'], 'failed')
        self.assertTrue(any('duplicate evidence' in e for e in res_dup['validation_errors']))

        items = self._build_items()[1:]
        res_missing = aggregate_workflow_evidence(self.manifest, items, self.provenance)
        self.assertEqual(res_missing['status'], 'failed')
        self.assertEqual(res_missing['summary']['missing'], 1)

    def test_rejects_cancelled_skipped_blocked_and_payload_contract_failures(self):
        for conclusion in ('cancelled', 'failure', 'skipped', 'timed_out'):
            with self.subTest(conclusion=conclusion):
                items = self._build_items()
                items[1]['conclusion'] = conclusion
                res = aggregate_workflow_evidence(self.manifest, items, self.provenance)
                self.assertEqual(res['status'], 'failed')

        for bad_status in ('failed', 'cancelled', 'skipped', 'blocked', 'diagnostic', 'incomplete', 'pending'):
            with self.subTest(status=bad_status):
                items = self._build_items()
                items[4]['payload']['status'] = bad_status
                res = aggregate_workflow_evidence(self.manifest, items, self.provenance)
                self.assertEqual(res['status'], 'failed')

        items = self._build_items()
        items[7]['payload']['ctest_modules_ok'] = False
        self.assertEqual(aggregate_workflow_evidence(self.manifest, items, self.provenance)['status'], 'failed')

        items = self._build_items()
        opt_item = next(i for i in items if i['id'] == 'ci:option-matrix')
        opt_item['payload']['discovery_diff']['passed'] = False
        self.assertEqual(aggregate_workflow_evidence(self.manifest, items, self.provenance)['status'], 'failed')

        items = self._build_items()
        cli_item = next(i for i in items if i['id'] == 'ci:native-cli-windows-x64')
        cli_item['payload']['cases'][0]['passed'] = False
        self.assertEqual(aggregate_workflow_evidence(self.manifest, items, self.provenance)['status'], 'failed')

        items = self._build_items()
        items[2]['payload']['verified_objects'] = []
        self.assertEqual(aggregate_workflow_evidence(self.manifest, items, self.provenance)['status'], 'failed')

    def test_corrupt_or_missing_files_preserve_junit_and_summary_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            bad_json = tmp_dir / 'bad.json'
            bad_json.write_text('{not valid json', encoding='utf-8')
            items = load_evidence_items([
                ('dcmtk-validation:pr', bad_json, {'conclusion': 'success'}),
                ('fuzzing:campaign', tmp_dir / 'missing.json', {'conclusion': 'success'}),
            ])
            res = aggregate_workflow_evidence(self.manifest, items, self.provenance)
            self.assertEqual(res['status'], 'failed')
            out_dir = tmp_dir / 'out'
            save_workflow_manifest(out_dir, res)
            self.assertIn(': FAILED', (out_dir / 'evidence-manifest.txt').read_text(encoding='utf-8'))
            counts = junit_counts(out_dir / 'evidence-manifest.xml')
            self.assertGreater(counts['failed'], 0)
            self.assertEqual(counts['skipped'], 0)

    def test_evaluate_reproducibility_and_cli(self):
        runs = [
            dict(
                status='passed',
                run_id=f'run-{i}',
                run_attempt=1,
                provenance=dict(
                    source_revision=self.SHA,
                    source_digest=self.SRC_DIGEST,
                    manifest_digest=self.MAN_DIGEST,
                ),
                validation_errors=[],
            )
            for i in range(3)
        ]
        self.assertEqual(evaluate_reproducibility(runs, self.SHA, required_runs=3)['status'], 'passed')
        self.assertEqual(evaluate_reproducibility(runs[:2], self.SHA, required_runs=3)['status'], 'failed')
        dup_runs = [runs[0], copy.deepcopy(runs[0]), runs[1]]
        self.assertEqual(evaluate_reproducibility(dup_runs, self.SHA, required_runs=3)['status'], 'failed')
        retried = copy.deepcopy(runs)
        retried[1]['run_attempt'] = 2
        self.assertEqual(evaluate_reproducibility(retried, self.SHA, required_runs=3)['status'], 'failed')

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            specs = []
            for idx, item in enumerate(self._build_items()):
                p = tmp_dir / f'{idx}.json'
                p.write_text(json.dumps(item['payload']), encoding='utf-8')
                specs.append(dict(id=item['id'], path=str(p), conclusion='success', run_id=item['run_id'], run_attempt=1))
            inputs_path = tmp_dir / 'inputs.json'
            inputs_path.write_text(json.dumps(specs), encoding='utf-8')
            out_dir = tmp_dir / 'agg'
            proc_ok = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / 'validation/dcmtk/report.py'),
                    'aggregate',
                    '--manifest', str(ROOT / 'validation/dcmtk/evidence_manifest.json'),
                    '--source-revision', self.SHA,
                    '--source-digest', self.SRC_DIGEST,
                    '--manifest-digest', self.MAN_DIGEST,
                    '--peer-revision', self.PEER_REV,
                    '--inputs-json', str(inputs_path),
                    '--output', str(out_dir),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc_ok.returncode, 0, proc_ok.stdout + proc_ok.stderr)
            self.assertTrue((out_dir / 'evidence-manifest.xml').is_file())

            proc_bad = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / 'validation/dcmtk/report.py'),
                    'aggregate',
                    '--manifest', str(ROOT / 'validation/dcmtk/evidence_manifest.json'),
                    '--source-revision', 'wrongsha',
                    '--inputs-json', str(inputs_path),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc_bad.returncode, 1)

            run_files = []
            for i, run in enumerate(runs):
                rp = tmp_dir / f'r-{i}.json'
                rp.write_text(json.dumps(run), encoding='utf-8')
                run_files.extend(['--run', str(rp)])
            rep_ok = subprocess.run(
                [sys.executable, str(ROOT / 'validation/dcmtk/report.py'), 'reproducibility',
                 '--source-revision', self.SHA, '--min-runs', '3', *run_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(rep_ok.returncode, 0, rep_ok.stdout + rep_ok.stderr)


class TriggerPathsTests(unittest.TestCase):
    def test_dcmtk_validation_workflow_includes_web_and_vcpkg_triggers(self):
        text = (ROOT / '.github/workflows/dcmtk-validation.yml').read_text(encoding='utf-8')
        pr_section = text.split('pull_request:', 1)[1].split('push:', 1)[0]
        push_section = text.split('push:', 1)[1].split('permissions:', 1)[0]
        for marker in ("'web/**'", "'vcpkg.json'", "'vcpkg-configuration.json'"):
            self.assertIn(marker, pr_section)
            self.assertIn(marker, push_section)


if __name__=='__main__':
    unittest.main()
