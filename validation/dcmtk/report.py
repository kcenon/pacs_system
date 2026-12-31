"""Evidence and release-readiness gate; Python standard library only."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import xml.etree.ElementTree as ET
from inventory import evaluate_inventory

VALID_CONCLUSIONS = ('success',)
SUPPORTED_EVIDENCE_KINDS = (
    'dcmtk-validation',
    'fuzz_campaign',
    'cloud-sdk',
    'source-install',
    'cpp20-modules',
    'build-options',
    'native-cli-peer',
)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def junit_counts(path):
    root = ET.parse(path).getroot()
    cases = list(root.iter('testcase'))
    if not cases:
        raise ValueError('JUnit contains no test cases')
    return dict(tests=len(cases),
                failed=sum(c.find('failure') is not None or c.find('error') is not None for c in cases),
                skipped=sum(c.find('skipped') is not None or c.get('status') in ('notrun', 'disabled') for c in cases))


def write_junit(path, cases):
    root = ET.Element('testsuite', name='pacs-dcmtk-validation', tests=str(len(cases)),
                      failures=str(sum(c['status'] != 'passed' for c in cases)))
    for result in cases:
        case = ET.SubElement(root, 'testcase', classname='pacs.validation', name=result['id'],
                             time=str(result.get('seconds', 0)))
        if result['status'] != 'passed':
            ET.SubElement(case, 'failure', type=result['status'],
                          message=result.get('detail', result['status'])).text = result.get('detail', '')
        ET.SubElement(case, 'system-out').text = json.dumps(result, ensure_ascii=False)
    ET.ElementTree(root).write(path, encoding='utf-8', xml_declaration=True)


def passed(result):
    return (isinstance(result, dict) and result.get('status') == 'passed'
            and type(result.get('tests')) is int and result['tests'] > 0
            and type(result.get('skipped')) is int and result['skipped'] == 0
            and type(result.get('failed')) is int and result['failed'] == 0)


# The only reasons a component may stay out of a lane (#1328): a pull request run has no provider account, cannot
# wait for an endurance run, and runs on one platform. A lane that leaves any component out certifies nothing about
# completeness; only "full" does.
LANE_EXCLUSION_CATEGORIES = ('provider', 'endurance', 'platform')


def components_in_lane(manifest, lane):
    """IDs of the components a lane runs. A component without "lanes" belongs to every lane."""
    return [spec['id'] for spec in manifest['components'] if lane in spec.get('lanes', manifest['lanes'])]


def evaluate(manifest, reports, provenance):
    """Missing/empty/skipped evidence cannot certify a feature or a complete run.

    provenance['lane'] (default "full") selects the components required in the uncompressed profile. Every lane
    requires all interop cases in every profile and fails on any selected case that did not pass. Only the full
    lane also fails on declared coverage gaps; another lane reports them, and the components it left out, as not
    certified."""
    errors, seen, evidence, inventories = [], set(), {}, {}
    profiles = manifest['profiles']
    lane = provenance.get('lane', 'full')
    if lane not in manifest['lanes']:
        errors.append(f'unknown lane: {lane}')
    selected = set(components_in_lane(manifest, lane))
    for report in reports:
        if not isinstance(report, dict):
            errors.append('invalid report object')
            continue
        profile = report.get('profile')
        if not isinstance(profile, str) or profile not in profiles or profile in seen:
            errors.append(f'duplicate or unknown profile: {profile}')
            continue
        seen.add(profile)
        for field, expected in provenance.items():
            if report.get(field) != expected:
                errors.append(f'{profile}: mismatched {field}')
        local = {}
        results = report.get('cases', [])
        if not isinstance(results, list):
            errors.append(f'{profile}: invalid case list')
            results = []
        for result in results:
            if not isinstance(result, dict):
                errors.append(f'{profile}: invalid case object')
                continue
            key = result.get('id')
            if not isinstance(key, str) or key in local:
                errors.append(f'{profile}: duplicate/invalid case ID: {key}')
                continue
            local[key] = result
        required = list(manifest['interop_cases'])
        if profile == 'uncompressed':
            required += [c['id'] for c in manifest['components'] if c['id'] in selected]
        for key in required:
            result = local.get(key)
            if result is None:
                errors.append(f'{profile}: missing {key}')
            elif not passed(result):
                errors.append(f'{profile}: {key}: {result.get("status")}: {result.get("detail", "invalid counts")}')
            evidence[f'{profile}/{key}'] = result
        for key in local.keys() - set(required):
            if local[key].get('status') != 'passed':
                errors.append(f'{profile}: additional failure {key}')
        if profile == 'uncompressed' and manifest.get('individual_test_inventory'):
            try:
                assessment = evaluate_inventory(report.get('test_inventory'),
                    {key: value.get('case_results') for key,value in local.items()})
            except (KeyError, TypeError, ValueError, AttributeError) as exc:
                assessment = dict(status='failed',errors=[f'invalid inventory evidence: {exc}'])
            inventories[profile] = assessment
            errors += [f'{profile}: inventory: {error}' for error in assessment['errors']]
    for profile in set(profiles) - seen:
        errors.append(f'missing profile: {profile}')
    gaps = [dict(feature=f['id'], requirement=g) for f in manifest['features'] for g in f.get('gaps', [])]
    outside = [dict(id=spec['id'], lanes=spec.get('lanes', sorted(manifest['lanes'])), **spec.get('lane_exclusion', {}))
               for spec in manifest['components'] if spec['id'] not in selected]
    features = []
    for feature in manifest['features']:
        required = [f'uncompressed/{key}' for key in feature['components'] if key in selected]
        required += [f'{p}/{key}' for p in profiles for key in feature['interop']]
        unselected = [key for key in feature['components'] if key not in selected]
        bad = [k for k in required if not passed(evidence.get(k))]
        features.append(dict(id=feature['id'], status='failed' if bad else
                             'incomplete' if feature.get('gaps') or unselected or not required else 'passed',
                             missing_or_failed=bad, gaps=feature.get('gaps', []), outside_lane=unselected))
    certifies = lane == 'full'
    return dict(schema_version=1, status='passed' if not errors and (not gaps or not certifies) else 'failed',
                lane=lane, certifies_completeness=certifies, outside_lane=outside,
                validation_errors=errors, coverage_gaps=gaps, features=features,
                provenance=provenance, test_inventories=inventories)


def validate_manifest(manifest):
    if manifest.get('individual_test_inventory'):
        requirements = manifest.get('support_requirements', [])
        if not requirements or len({r['case_id'] for r in requirements}) != len(requirements):
            raise ValueError('support requirement IDs must be nonempty and unique')
        fields = ('case_id','feature_id','support_status','condition','expected_outcome',
                  'oracle','fixture','execution_lane','owner_issue','evidence_schema')
        features_by_id = {f['id'] for f in manifest['features']}
        for requirement in requirements:
            if any(not requirement.get(field) for field in fields):
                raise ValueError('support requirement missing an evaluation or execution contract')
            if requirement['feature_id'] not in features_by_id:
                raise ValueError('support requirement references unknown feature')
        for feature in features_by_id:
            conditions = {r['condition'] for r in requirements if r['feature_id'] == feature}
            if not {'positive','negative'} <= conditions:
                raise ValueError(f'{feature}: positive and negative requirements are mandatory')
    lanes = manifest.get('lanes')
    if (not isinstance(lanes, dict) or 'full' not in lanes
            or any(not isinstance(text, str) or not text for text in lanes.values())):
        raise ValueError('lanes must describe every lane and include "full"')
    for spec in manifest['components']:
        if 'lanes' not in spec:
            if 'lane_exclusion' in spec:
                raise ValueError(f'{spec["id"]}: lane_exclusion without lanes')
            continue
        declared = spec['lanes']
        if (not isinstance(declared, list) or not declared or len(set(declared)) != len(declared)
                or set(declared) - set(lanes)):
            raise ValueError(f'{spec["id"]}: lanes must be a nonempty list of declared lanes')
        if 'full' not in declared:
            raise ValueError(f'{spec["id"]}: every component belongs to the full lane')
        exclusion = spec.get('lane_exclusion')
        if set(lanes) - set(declared):
            if (not isinstance(exclusion, dict) or exclusion.get('category') not in LANE_EXCLUSION_CATEGORIES
                    or not isinstance(exclusion.get('reason'), str) or not exclusion['reason']):
                raise ValueError(f'{spec["id"]}: a component left out of a lane needs lane_exclusion with a '
                                 f'category in {LANE_EXCLUSION_CATEGORIES} and a reason')
        elif exclusion is not None:
            raise ValueError(f'{spec["id"]}: lane_exclusion on a component in every lane')
    components = [c['id'] for c in manifest['components']]
    interop = manifest['interop_cases']
    ids = components + interop
    if not ids or len(ids) != len(set(ids)):
        raise ValueError('case IDs must be unique and nonempty')
    if not manifest['profiles'] or len(set(manifest['profiles'])) != len(manifest['profiles']):
        raise ValueError('profiles must be nonempty and unique')
    if 'uncompressed' not in manifest['profiles']:
        raise ValueError('uncompressed component profile is mandatory')
    features = manifest['features']
    if not features or len({f['id'] for f in features}) != len(features):
        raise ValueError('feature IDs must be nonempty and unique')
    used = set()
    for f in features:
        if not f['components'] and not f['interop'] and not f.get('gaps'):
            raise ValueError(f'{f["id"]}: no evidence or explicit coverage gap')
        if set(f['components']) - set(components) or set(f['interop']) - set(interop):
            raise ValueError(f'{f["id"]}: unknown evidence ID')
        used.update(f['components'] + f['interop'])
    if set(ids) - used:
        raise ValueError(f'unmapped evidence: {set(ids)-used}')


def save_summary(output, summary):
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    (output/'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    lane, outside = summary.get('lane', 'full'), summary.get('outside_lane', [])
    if summary.get('certifies_completeness', True):
        lines = [f'PACS full validation: {summary["status"].upper()}']
    else:
        lines = [f'PACS validation, lane {lane}: {summary["status"].upper()}',
                 f'Completeness: not certified by this lane; the full lane judges it '
                 f'(coverage gaps: {len(summary["coverage_gaps"])}; required components outside this lane: {len(outside)}).']
    lines += ['', 'Feature states (component tests do not establish external interoperability):']
    lines += [f'{f["id"]}: {f["status"]}' for f in summary['features']]
    lines += ['', 'Validation errors:'] + summary['validation_errors']
    lines += ['', 'Outstanding coverage requirements:']
    lines += [f'{g["feature"]}: {g["requirement"]}' for g in summary['coverage_gaps']]
    if outside:
        lines += ['', f'Required outside lane {lane}:']
        lines += [f'{c["id"]} (lanes: {", ".join(c["lanes"])}; {c.get("category")}): {c.get("reason")}' for c in outside]
    (output/'summary.txt').write_text('\n'.join(lines)+'\n')
    cases = [dict(id=f['id'], status=f['status'],
                  detail='; '.join(f['missing_or_failed'] + f['gaps'])) for f in summary['features']]
    cases += [dict(id=f'gate-{i}', status='failed', detail=e)
              for i,e in enumerate(summary['validation_errors'])]
    write_junit(output/'summary.xml', cases)


def validate_evidence_manifest(manifest):
    """Validate declarative cross-workflow evidence manifest schema (#1328)."""
    if not isinstance(manifest, dict) or manifest.get('schema_version') != 1:
        raise ValueError('evidence manifest must be a schema_version 1 object')
    entries = manifest.get('entries')
    if not isinstance(entries, list) or not entries:
        raise ValueError('evidence manifest entries must be a non-empty list')
    seen_ids = set()
    for spec in entries:
        if not isinstance(spec, dict):
            raise ValueError('each evidence manifest entry must be an object')
        entry_id = spec.get('id')
        workflow = spec.get('workflow')
        kind = spec.get('kind')
        if not isinstance(entry_id, str) or not entry_id or entry_id in seen_ids:
            raise ValueError(f'duplicate or invalid evidence entry id: {entry_id!r}')
        seen_ids.add(entry_id)
        if not isinstance(workflow, str) or not workflow:
            raise ValueError(f'{entry_id}: missing workflow path')
        if not isinstance(kind, str) or kind not in SUPPORTED_EVIDENCE_KINDS:
            raise ValueError(f'{entry_id}: unsupported evidence kind {kind!r}')
        required = spec.get('required', True)
        if not isinstance(required, bool):
            raise ValueError(f'{entry_id}: required must be a boolean')
        if not required:
            gap_reason = spec.get('gap_reason')
            if not isinstance(gap_reason, str) or not gap_reason:
                raise ValueError(f'{entry_id}: optional entry requires a non-empty gap_reason')
        if 'expected_fields' in spec and not isinstance(spec['expected_fields'], dict):
            raise ValueError(f'{entry_id}: expected_fields must be an object')
        if 'required_lane' in spec and (not isinstance(spec['required_lane'], str) or not spec['required_lane']):
            raise ValueError(f'{entry_id}: required_lane must be a non-empty string')
        for bool_key in ('require_complete', 'require_manifest_digest', 'require_source_digest'):
            if bool_key in spec and not isinstance(spec[bool_key], bool):
                raise ValueError(f'{entry_id}: {bool_key} must be a boolean')


def _resolve_field(obj, dotted_key):
    cur = obj
    for part in dotted_key.split('.'):
        if not isinstance(cur, dict) or part not in cur:
            return None, False
        cur = cur[part]
    return cur, True


def _extract_evidence_fields(payload):
    prov = payload.get('provenance') if isinstance(payload.get('provenance'), dict) else {}
    props = payload.get('platform_properties') if isinstance(payload.get('platform_properties'), dict) else {}
    source_revision = (
        payload.get('source_revision')
        if isinstance(payload.get('source_revision'), str) and payload.get('source_revision')
        else prov.get('source_revision', '')
    )
    source_digest = (
        payload.get('source_digest')
        if isinstance(payload.get('source_digest'), str) and payload.get('source_digest')
        else prov.get('source_digest', '')
    )
    manifest_digest = (
        payload.get('manifest_digest')
        if isinstance(payload.get('manifest_digest'), str) and payload.get('manifest_digest')
        else prov.get('manifest_digest', '')
    )
    peer_revision = (
        payload.get('peer_revision')
        if isinstance(payload.get('peer_revision'), str) and payload.get('peer_revision')
        else prov.get('peer_revision') or props.get('peer_revision', '')
    )
    kind = payload.get('kind')
    if not isinstance(kind, str) or not kind:
        if 'features' in payload and 'provenance' in payload and 'lane' in payload:
            kind = 'dcmtk-validation'
        elif payload.get('issue') == 1324 and 'checks' in payload and 'verified_objects' in payload:
            kind = 'cloud-sdk'
        else:
            kind = ''
    platform = {}
    for key in ('os', 'arch', 'compiler', 'cc', 'cxx'):
        val = payload.get(key)
        if isinstance(val, str) and val:
            platform[key] = val
    if props:
        for pkey, tkey in (('os', 'os'), ('machine', 'arch'), ('peer_mode', 'peer_mode')):
            pval = props.get(pkey)
            if isinstance(pval, str) and pval:
                platform[tkey] = pval
    options = {}
    for key in ('build_type', 'phase', 'lane'):
        val = payload.get(key)
        if isinstance(val, str) and val:
            options[key] = val
    if isinstance(payload.get('pacs_cmake_args'), list):
        options['pacs_cmake_args'] = list(payload['pacs_cmake_args'])
    if isinstance(payload.get('profiles'), dict):
        options['profiles'] = sorted(payload['profiles'].keys())
    return dict(
        kind=kind,
        source_revision=source_revision,
        source_digest=source_digest,
        manifest_digest=manifest_digest,
        peer_revision=peer_revision,
        peers=payload.get('peers'),
        platform=platform,
        options=options,
    )


def _validate_kind_payload(kind, payload, spec):
    errs = []
    status = payload.get('status')
    if status != 'passed':
        errs.append(f'status is {status!r}, expected "passed"')
    if kind == 'dcmtk-validation':
        if payload.get('validation_errors'):
            errs.append(f'non-empty validation_errors ({len(payload["validation_errors"])})')
        required_lane = spec.get('required_lane')
        if required_lane and payload.get('lane') != required_lane:
            errs.append(f'lane is {payload.get("lane")!r}, expected {required_lane!r}')
        if spec.get('require_complete'):
            if payload.get('certifies_completeness') is not True:
                errs.append('certifies_completeness is not true')
            if payload.get('coverage_gaps'):
                errs.append(f'coverage_gaps present ({len(payload["coverage_gaps"])})')
            for feat in payload.get('features') or []:
                if not isinstance(feat, dict) or feat.get('status') != 'passed':
                    fid = feat.get('id') if isinstance(feat, dict) else '?'
                    errs.append(f'feature {fid} status is not passed')
    elif kind == 'fuzz_campaign':
        if payload.get('errors'):
            errs.append(f'non-empty fuzz errors ({len(payload["errors"])})')
        if type(payload.get('failed')) is not int or payload['failed'] != 0:
            errs.append(f'fuzz failed count must be 0, got {payload.get("failed")!r}')
        if type(payload.get('skipped')) is not int or payload['skipped'] != 0:
            errs.append(f'fuzz skipped count must be 0, got {payload.get("skipped")!r}')
        if type(payload.get('tests')) is not int or payload['tests'] <= 0:
            errs.append(f'fuzz tests count must be positive, got {payload.get("tests")!r}')
    elif kind == 'cloud-sdk':
        if payload.get('error'):
            errs.append(f'cloud-sdk error: {payload["error"]}')
        verified = payload.get('verified_objects')
        if not isinstance(verified, list) or not verified:
            errs.append('verified_objects must be a non-empty list')
        checks = payload.get('checks')
        suite = checks.get('sdk_test_suite') if isinstance(checks, dict) else None
        if (not isinstance(suite, dict)
                or suite.get('returncode') != 0
                or type(suite.get('tests')) is not int or suite['tests'] <= 0
                or type(suite.get('failed')) is not int or suite['failed'] != 0
                or type(suite.get('skipped')) is not int or suite['skipped'] != 0):
            errs.append('invalid or failing checks.sdk_test_suite')
    elif kind == 'source-install':
        if payload.get('consumer_exit_code') != 0:
            errs.append(f'consumer_exit_code is {payload.get("consumer_exit_code")!r}, expected 0')
    elif kind == 'cpp20-modules':
        for flag in ('module_example_ok', 'module_example_dcm_ok', 'ctest_modules_ok'):
            if payload.get(flag) is not True:
                errs.append(f'{flag} must be true')
    elif kind == 'build-options':
        diff = payload.get('discovery_diff')
        if not isinstance(diff, dict) or diff.get('passed') is not True:
            errs.append('discovery_diff.passed must be true')
        profiles = payload.get('profiles')
        if not isinstance(profiles, dict) or not profiles:
            errs.append('profiles must be a non-empty object')
        else:
            for pname, pdata in sorted(profiles.items()):
                if not isinstance(pdata, dict) or pdata.get('status') != 'passed':
                    errs.append(f'profile {pname} did not pass')
        contracts = payload.get('negative_contracts')
        if not isinstance(contracts, list) or not contracts:
            errs.append('negative_contracts must be a non-empty list')
        else:
            for contract in contracts:
                if not isinstance(contract, dict) or contract.get('passed') is not True:
                    cid = contract.get('id') if isinstance(contract, dict) else '?'
                    errs.append(f'negative contract {cid} did not pass')
    elif kind == 'native-cli-peer':
        if payload.get('error'):
            errs.append(f'native-cli-peer error: {payload["error"]}')
        cases = payload.get('cases')
        if not isinstance(cases, list) or not cases:
            errs.append('native-cli-peer cases must be non-empty')
        else:
            for case in cases:
                if not isinstance(case, dict) or case.get('passed') is not True:
                    cid = case.get('id') if isinstance(case, dict) else '?'
                    errs.append(f'native-cli case {cid} did not pass')
    return errs


def _parse_run_attempt(item, payload):
    raw = item.get('run_attempt')
    if raw in (None, '') and isinstance(payload, dict):
        raw = payload.get('run_attempt')
    if raw in (None, ''):
        return None, None
    if isinstance(raw, bool) or not isinstance(raw, (int, str)):
        return None, f'invalid run_attempt {raw!r}'
    try:
        attempt = int(raw)
    except ValueError:
        return None, f'invalid run_attempt {raw!r}'
    if attempt != 1:
        return attempt, f'run_attempt is {attempt}; retries cannot mask an earlier failure'
    return attempt, None


def _validate_single_evidence_item(entry_id, spec, item, expected_provenance):
    errs = []
    if item.get('parse_error'):
        errs.append(f'corrupted or unreadable evidence: {item["parse_error"]}')
    conclusion = item.get('conclusion')
    if conclusion is not None and conclusion not in VALID_CONCLUSIONS:
        errs.append(f'job conclusion is {conclusion!r}, expected "success"')
    payload = item.get('payload')
    if not isinstance(payload, dict):
        if not errs:
            errs.append('evidence payload must be a JSON object')
        return errs, dict(kind='', source_revision='', source_digest='', manifest_digest='',
                          peer_revision='', peers=None, platform={}, options={}), None

    attempt, attempt_err = _parse_run_attempt(item, payload)
    if attempt_err:
        errs.append(attempt_err)

    meta = _extract_evidence_fields(payload)
    if meta['kind'] != spec['kind']:
        errs.append(f'kind is {meta["kind"]!r}, expected {spec["kind"]!r}')
    if meta['source_revision'] != expected_provenance['source_revision']:
        errs.append(f'mismatched source_revision: {meta["source_revision"]!r} != {expected_provenance["source_revision"]!r}')

    expected_src_digest = expected_provenance.get('source_digest')
    if spec.get('require_source_digest') and not meta['source_digest']:
        errs.append('missing required source_digest')
    elif expected_src_digest and meta['source_digest'] and meta['source_digest'] != expected_src_digest:
        errs.append(f'mismatched source_digest: {meta["source_digest"]!r} != {expected_src_digest!r}')

    expected_manifest_digest = expected_provenance.get('manifest_digest')
    if spec.get('require_manifest_digest') and not meta['manifest_digest']:
        errs.append('missing required manifest_digest')
    elif expected_manifest_digest and meta['manifest_digest'] and meta['manifest_digest'] != expected_manifest_digest:
        errs.append(f'mismatched manifest_digest: {meta["manifest_digest"]!r} != {expected_manifest_digest!r}')

    expected_peer = expected_provenance.get('peer_revision')
    if expected_peer and meta['peer_revision'] and meta['peer_revision'] != expected_peer:
        errs.append(f'mismatched peer_revision: {meta["peer_revision"]!r} != {expected_peer!r}')

    for field_key, expected_val in (spec.get('expected_fields') or {}).items():
        actual_val, present = _resolve_field(payload, field_key)
        if not present or actual_val != expected_val:
            errs.append(f'field {field_key} is {actual_val!r}, expected {expected_val!r}')

    errs.extend(_validate_kind_payload(spec['kind'], payload, spec))
    return errs, meta, attempt


def aggregate_workflow_evidence(manifest, evidence_items, expected_provenance, certify_completeness=False):
    """Aggregate cross-workflow CI evidence at a single source commit SHA (#1328)."""
    validate_evidence_manifest(manifest)
    if not isinstance(expected_provenance, dict) or not isinstance(expected_provenance.get('source_revision'), str) or not expected_provenance['source_revision']:
        raise ValueError('expected_provenance must include a non-empty source_revision')
    if not isinstance(evidence_items, list):
        raise ValueError('evidence_items must be a list')

    specs = {spec['id']: spec for spec in manifest['entries']}
    errors = []
    supplied = {}
    for item in evidence_items:
        if not isinstance(item, dict):
            errors.append('invalid evidence item object')
            continue
        entry_id = item.get('id')
        if not isinstance(entry_id, str) or entry_id not in specs:
            errors.append(f'unknown evidence entry id: {entry_id!r}')
            continue
        if entry_id in supplied:
            errors.append(f'duplicate evidence for {entry_id}; retries cannot overwrite an entry')
            continue
        supplied[entry_id] = item

    entry_records = []
    coverage_gaps = []
    counts = dict(passed=0, failed=0, missing=0, incomplete=0)

    for spec in manifest['entries']:
        entry_id = spec['id']
        required = spec.get('required', True)
        item = supplied.get(entry_id)
        if item is None:
            if required:
                err = f'missing required evidence: {entry_id} ({spec["workflow"]})'
                errors.append(err)
                counts['missing'] += 1
                entry_records.append(dict(id=entry_id, workflow=spec['workflow'], kind=spec['kind'],
                                          required=True, status='missing', errors=[err]))
            else:
                reason = spec['gap_reason']
                coverage_gaps.append(dict(id=entry_id, workflow=spec['workflow'], reason=reason))
                counts['incomplete'] += 1
                entry_records.append(dict(id=entry_id, workflow=spec['workflow'], kind=spec['kind'],
                                          required=False, status='incomplete', reason=reason, errors=[]))
            continue

        item_errs, meta, attempt = _validate_single_evidence_item(entry_id, spec, item, expected_provenance)
        record = dict(
            id=entry_id,
            workflow=spec['workflow'],
            kind=spec['kind'],
            required=required,
            job=item.get('job') or (item.get('payload') or {}).get('job', ''),
            run_id=item.get('run_id') or (item.get('payload') or {}).get('run_id', ''),
            run_attempt=attempt,
            conclusion=item.get('conclusion', ''),
            source_revision=meta['source_revision'],
            source_digest=meta['source_digest'],
            manifest_digest=meta['manifest_digest'],
            peer_revision=meta['peer_revision'],
            peers=meta['peers'],
            platform=meta['platform'],
            options=meta['options'],
            artifact_digest=item.get('artifact_digest', ''),
            path=item.get('path', ''),
            errors=item_errs,
        )
        if item_errs:
            record['status'] = 'failed'
            counts['failed'] += 1
            errors.extend(f'{entry_id}: {err}' for err in item_errs)
        else:
            record['status'] = 'passed'
            counts['passed'] += 1
        entry_records.append(record)

    complete = not errors and not coverage_gaps and counts['passed'] == len(manifest['entries'])
    status = 'passed' if not errors and (not certify_completeness or complete) else 'failed'
    return dict(
        schema_version=1,
        kind='cross-workflow-evidence',
        status=status,
        certifies_completeness=complete,
        provenance=dict(expected_provenance),
        summary=dict(total=len(manifest['entries']), **counts),
        entries=entry_records,
        validation_errors=errors,
        coverage_gaps=coverage_gaps,
    )


def evaluate_reproducibility(runs, expected_revision, required_runs=3):
    """Require repeated consecutive clean runs at the exact same source revision (#1328)."""
    if not isinstance(expected_revision, str) or not expected_revision:
        raise ValueError('expected_revision must be a non-empty string')
    if type(required_runs) is not int or required_runs < 1:
        raise ValueError('required_runs must be a positive integer')
    if not isinstance(runs, list):
        raise ValueError('runs must be a list')

    errors = []
    seen_run_ids = []
    seen_id_set = set()
    passed_runs = 0
    source_digests = set()
    manifest_digests = set()

    for idx, run in enumerate(runs):
        label = f'run[{idx}]'
        if not isinstance(run, dict):
            errors.append(f'{label}: invalid run object')
            continue
        prov = run.get('provenance') if isinstance(run.get('provenance'), dict) else {}
        raw_id = run.get('run_id') if run.get('run_id') not in (None, '') else prov.get('run_id', '')
        run_id = str(raw_id) if isinstance(raw_id, int) and not isinstance(raw_id, bool) else raw_id
        if not isinstance(run_id, str) or not run_id:
            errors.append(f'{label}: missing unique run_id')
        elif run_id in seen_id_set:
            errors.append(f'{label}: duplicate run_id {run_id!r}')
        else:
            seen_id_set.add(run_id)
            seen_run_ids.append(run_id)

        _, attempt_err = _parse_run_attempt(run, run)
        if attempt_err:
            errors.append(f'{label}: {attempt_err}')

        rev = (
            run.get('source_revision')
            if isinstance(run.get('source_revision'), str) and run.get('source_revision')
            else prov.get('source_revision', '')
        )
        if rev != expected_revision:
            errors.append(f'{label}: mismatched source_revision {rev!r} != {expected_revision!r}')

        s_dig = (
            run.get('source_digest')
            if isinstance(run.get('source_digest'), str) and run.get('source_digest')
            else prov.get('source_digest', '')
        )
        if s_dig:
            source_digests.add(s_dig)
        m_dig = (
            run.get('manifest_digest')
            if isinstance(run.get('manifest_digest'), str) and run.get('manifest_digest')
            else prov.get('manifest_digest', '')
        )
        if m_dig:
            manifest_digests.add(m_dig)

        run_ok = run.get('status') == 'passed' and not run.get('validation_errors') and not run.get('errors')
        if not run_ok:
            errors.append(f'{label}: status is {run.get("status")!r} or contains validation errors')
        if run_ok and not attempt_err and rev == expected_revision and isinstance(run_id, str) and run_id:
            passed_runs += 1

    if len(source_digests) > 1:
        errors.append(f'inconsistent source_digest across runs: {sorted(source_digests)}')
    if len(manifest_digests) > 1:
        errors.append(f'inconsistent manifest_digest across runs: {sorted(manifest_digests)}')
    if len(runs) < required_runs:
        errors.append(f'observed {len(runs)} run(s), expected at least {required_runs}')

    return dict(
        schema_version=1,
        kind='reproducibility',
        source_revision=expected_revision,
        required_runs=required_runs,
        observed_runs=len(runs),
        passed_runs=passed_runs,
        status='passed' if not errors else 'failed',
        run_ids=seen_run_ids,
        validation_errors=errors,
    )


def load_evidence_items(specs):
    """Load JSON evidence files while preserving corrupt/missing file errors for the summary."""
    items = []
    for spec in specs:
        if isinstance(spec, dict):
            entry_id = spec.get('id', '')
            path = Path(str(spec.get('path', '')))
            meta = {k: v for k, v in spec.items() if k not in ('id', 'path')}
        else:
            entry_id, raw_path, meta = spec
            path = Path(str(raw_path))
            meta = dict(meta or {})
        item = dict(id=entry_id, path=str(path), **meta)
        try:
            item['artifact_digest'] = digest(path)
            item['payload'] = json.loads(path.read_text(encoding='utf-8'))
        except (OSError, json.JSONDecodeError, ValueError) as exc:
            item['payload'] = None
            item['parse_error'] = str(exc)
        items.append(item)
    return items


def save_workflow_manifest(output, aggregate):
    """Write cross-workflow evidence manifest JSON, text summary, and JUnit XML."""
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    (output/'evidence-manifest.json').write_text(json.dumps(aggregate, indent=2) + '\n', encoding='utf-8')
    lines = [
        f'PACS cross-workflow evidence ({aggregate["provenance"]["source_revision"]}): {aggregate["status"].upper()}',
        f'Completeness certified: {aggregate["certifies_completeness"]} '
        f'(passed: {aggregate["summary"]["passed"]}/{aggregate["summary"]["total"]}; '
        f'failed: {aggregate["summary"]["failed"]}; missing: {aggregate["summary"]["missing"]}; '
        f'gaps: {aggregate["summary"]["incomplete"]})',
        '',
        'Entries:',
    ]
    for entry in aggregate['entries']:
        detail = f' [{"; ".join(entry["errors"])}]' if entry.get('errors') else (
            f' [{entry["reason"]}]' if entry.get('reason') else ''
        )
        lines.append(f'{entry["id"]} ({entry["workflow"]}): {entry["status"]}{detail}')
    if aggregate['validation_errors']:
        lines += ['', 'Validation errors:'] + aggregate['validation_errors']
    if aggregate['coverage_gaps']:
        lines += ['', 'Coverage gaps:'] + [f'{g["id"]}: {g["reason"]}' for g in aggregate['coverage_gaps']]
    (output/'evidence-manifest.txt').write_text('\n'.join(lines) + '\n', encoding='utf-8')

    cases = [
        dict(
            id=entry['id'],
            status='passed' if entry['status'] == 'passed' else 'failed',
            detail='; '.join(entry.get('errors') or ([entry['reason']] if entry.get('reason') else [entry['status']])),
        )
        for entry in aggregate['entries']
    ]
    cases += [
        dict(id=f'gate-{idx}', status='failed', detail=err)
        for idx, err in enumerate(aggregate['validation_errors'])
    ]
    write_junit(output/'evidence-manifest.xml', cases)


def main(argv=None):
    parser = argparse.ArgumentParser(description='Aggregate PACS validation and workflow evidence (#1328).')
    sub = parser.add_subparsers(dest='command', required=True)

    agg = sub.add_parser('aggregate', help='Aggregate cross-workflow JSON evidence at one commit SHA.')
    agg.add_argument('--manifest', type=Path, required=True)
    agg.add_argument('--source-revision', required=True)
    agg.add_argument('--source-digest', default='')
    agg.add_argument('--manifest-digest', default='')
    agg.add_argument('--peer-revision', default='')
    agg.add_argument('--evidence', action='append', default=[], help='ID=PATH evidence mapping')
    agg.add_argument('--inputs-json', type=Path, help='JSON array of {id, path, ...} input specs')
    agg.add_argument('--certify-completeness', action='store_true')
    agg.add_argument('--output', type=Path)

    rep = sub.add_parser('reproducibility', help='Verify consecutive clean runs at one commit SHA.')
    rep.add_argument('--source-revision', required=True)
    rep.add_argument('--run', type=Path, action='append', required=True)
    rep.add_argument('--min-runs', type=int, default=3)
    rep.add_argument('--output', type=Path)

    args = parser.parse_args(argv)
    if args.command == 'aggregate':
        manifest = json.loads(args.manifest.read_text(encoding='utf-8'))
        specs = []
        if args.inputs_json:
            specs.extend(json.loads(args.inputs_json.read_text(encoding='utf-8')))
        for raw in args.evidence:
            if '=' not in raw:
                parser.error(f'--evidence must be ID=PATH, got {raw!r}')
            eid, path_str = raw.split('=', 1)
            specs.append((eid, path_str, {}))
        prov = dict(source_revision=args.source_revision)
        for k, v in (('source_digest', args.source_digest), ('manifest_digest', args.manifest_digest),
                     ('peer_revision', args.peer_revision)):
            if v:
                prov[k] = v
        items = load_evidence_items(specs)
        result = aggregate_workflow_evidence(manifest, items, prov, certify_completeness=args.certify_completeness)
        if args.output:
            save_workflow_manifest(args.output, result)
            print((args.output/'evidence-manifest.txt').read_text(encoding='utf-8'), flush=True)
        else:
            print(json.dumps(result, indent=2), flush=True)
        return 0 if result['status'] == 'passed' else 1

    runs = []
    for path in args.run:
        try:
            runs.append(json.loads(path.read_text(encoding='utf-8')))
        except (OSError, json.JSONDecodeError) as exc:
            runs.append(dict(status='failed', validation_errors=[f'{path}: {exc}']))
    result = evaluate_reproducibility(runs, args.source_revision, required_runs=args.min_runs)
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        (args.output/'reproducibility.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(result, indent=2), flush=True)
    return 0 if result['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
