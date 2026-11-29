import csv
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import unittest

SCRIPT = os.path.join(os.path.dirname(__file__), 'get_results-compare.py')
PROBABILITIES = (0.5, 0.7, 0.9)


def fmt(value):
    return ('%.10f' % value).rstrip('0').rstrip('.') or '0'


def active_ids(availability):
    if availability == 0.0:
        return []
    if availability == 0.5:
        return [100]
    return [100, 101]


def cases():
    result = []
    for probability in PROBABILITIES:
        for availability in (0.0, 0.5, 1.0):
            result.append({
                'probability': probability, 'availability': availability,
                'forwarding': 'geocast', 'runs': 1,
            })
        for forwarding, availability in (
            ('broadcast', 0.0), ('push-vndn', 0.0),
            ('push-vndn', 1.0), ('dcn-roundabout', 0.0),
        ):
            result.append({
                'probability': probability, 'availability': availability,
                'forwarding': forwarding, 'runs': 1,
            })
    return result


def write_file(path, content):
    with open(path, 'wb') as output:
        output.write(content)
    return hashlib.sha256(content).hexdigest()


def trace_text(availability, fully_deliver):
    alert_a = '/alert/emergency/veh/10/seq=1/v=1000000000/geo'
    alert_b = '/alert/emergency/veh/13/seq=1/v=2000000000/geo'
    rows = []
    for node in active_ids(availability):
        rows.append(f'rsu_active,0.000000000,{node},-,0')
    rows.extend((
        f'send,1.000000000,10,{alert_a},2',
        f'target,1.000000000,11,{alert_a},0',
        f'target,1.000000000,12,{alert_a},0',
        f'send,2.000000000,13,{alert_b},1',
        f'target,2.000000000,14,{alert_b},0',
    ))
    if fully_deliver:
        rows.extend((
            f'recv,1.010000000,11,{alert_a},0',
            f'recv,1.030000000,12,{alert_a},0',
            f'recv,1.005000000,10,{alert_a},0',
            f'recv,1.006000000,99,{alert_a},0',
            f'recv,1.010000000,11,{alert_a},0',
            f'recv,1.101000000,11,{alert_a},0',
            f'rx,1.010000000,11,{alert_a},0',
            f'rx,1.011000000,11,{alert_a},0',
            f'rx,1.012000000,12,{alert_a},0',
            f'tx_data_wifi,1.001000000,10,{alert_a},100',
            f'tx_data_wifi,2.001000000,13,{alert_b},120',
        ))
    rows.extend((
        f'in,1.002000000,11,{alert_a},0',
        f'dup,1.003000000,11,{alert_a},0',
    ))
    return ('\n'.join(rows) + '\n').encode('utf-8')


def make_fixture(folder, *, mismatch=False, cases_override=None):
    fixture_cases = cases() if cases_override is None else cases_override
    manifest = {
        'schema_version': 1,
        'cases': fixture_cases,
        'availability_semantics': 'nominal requested RSU activation probability',
        'requested_seed': 1,
        'run_seed_base': 46,
        'start_time': 60,
        'stop_time': 120,
        'threshold': 0.5,
        'sumo_version': 'SUMO 1.20.0',
        'source_revision': 'fixture-revision',
        'source_dirty': False,
        'input_hashes': {
            name: {'path': path, 'sha256': '0' * 64}
            for name, path in (
                ('scene_binary', 'build/scratch/scene-compare'),
                ('sumo_config', 'sumo/scene/scene.sumocfg'),
                ('sumo_network', 'sumo/scene/scene.net.xml'),
            )
        },
        'artifacts': [],
        'trace_files': [],
    }
    probabilities = sorted({case['probability'] for case in fixture_cases})
    for probability in probabilities:
        name = f'routes-p-{fmt(probability)}.rou.xml'
        digest = write_file(os.path.join(folder, name), b'route fixture\n')
        manifest['artifacts'].append({
            'kind': 'route', 'path': name, 'probability': probability,
            'sha256': digest,
        })
        max_runs = max(case['runs'] for case in fixture_cases
                       if case['probability'] == probability)
        for run in range(1, max_runs + 1):
            mobility = f'mobility-p-{fmt(probability)}-run-{run}.tcl'
            digest = write_file(os.path.join(folder, mobility), b'mobility fixture\n')
            manifest['artifacts'].append({
                'kind': 'mobility', 'path': mobility, 'probability': probability,
                'run': run, 'sha256': digest,
            })

    for case in manifest['cases']:
        probability = case['probability']
        availability = case['availability']
        forwarding = case['forwarding']
        for run in range(1, case['runs'] + 1):
            name = (
                f"b-{forwarding}-p-{fmt(probability)}-a-{fmt(availability)}-run-{run}.csv"
            )
            fully_deliver = forwarding != 'broadcast'
            content = trace_text(availability, fully_deliver)
            if mismatch and forwarding == 'push-vndn' and probability == 0.5 \
                    and availability == 0.0:
                content = content.replace(
                    b'target,1.000000000,12,/alert/emergency/veh/10/seq=1/v=1000000000/geo,0',
                    b'target,1.000000000,15,/alert/emergency/veh/10/seq=1/v=1000000000/geo,0',
                )
            digest = write_file(os.path.join(folder, name), content)
            manifest['trace_files'].append({
                'probability': probability,
                'availability': availability,
                'forwarding': forwarding,
                'run': run,
                'rng_seed': 1,
                'rng_run': 46 + run,
                'path': name,
                'sha256': digest,
                'active_rsus': active_ids(availability),
            })
    with open(os.path.join(folder, 'benchmark.json'), 'w', encoding='utf-8') as output:
        json.dump(manifest, output)


class ComparisonResultsTests(unittest.TestCase):
    def test_metrics_and_paired_contrast_use_fixed_targets(self):
        with tempfile.TemporaryDirectory() as folder:
            make_fixture(folder)
            result = subprocess.run(
                [sys.executable, SCRIPT, folder], capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)

            with open(os.path.join(folder, 'benchmark-results.csv'), newline='', encoding='utf-8') as source:
                rows = list(csv.DictReader(source))
            self.assertEqual(len(rows), 21)
            geocast = next(row for row in rows if row['probability'] == '0.5'
                           and row['availability'] == '0' and row['forwarding'] == 'geocast')
            self.assertEqual(geocast['generated_alerts'], '2')
            self.assertEqual(geocast['scored_alerts'], '2')
            self.assertEqual(geocast['target_pairs'], '3')
            self.assertEqual(geocast['delivered_alerts'], '1')
            self.assertAlmostEqual(float(geocast['pdr_pct']), 50.0)
            self.assertAlmostEqual(float(geocast['psr_pct']), 25.0)
            self.assertAlmostEqual(float(geocast['delay_ms']), 20.0)
            self.assertAlmostEqual(float(geocast['duplicate_pct']), 100.0 / 3.0)
            self.assertAlmostEqual(float(geocast['failure_pct']), 50.0)
            self.assertAlmostEqual(float(geocast['tx_data_wifi_packets_per_alert']), 1.0)
            self.assertAlmostEqual(float(geocast['tx_data_wifi_ndn_bytes_per_alert']), 110.0)

            with open(os.path.join(folder, 'benchmark-paired.csv'), newline='', encoding='utf-8') as source:
                paired = list(csv.DictReader(source))
            self.assertEqual(len(paired), 90)
            contrast = next(row for row in paired if row['probability'] == '0.5'
                            and row['left_forwarding'] == 'geocast'
                            and row['left_availability'] == '0'
                            and row['right_forwarding'] == 'broadcast'
                            and row['metric'] == 'pdr_pct')
            self.assertEqual(contrast['pairs'], '1')
            self.assertAlmostEqual(float(contrast['mean_delta']), 50.0)

    def test_paired_target_mismatch_fails_without_publishing_reports(self):
        with tempfile.TemporaryDirectory() as folder:
            make_fixture(folder, mismatch=True)
            result = subprocess.run(
                [sys.executable, SCRIPT, folder], capture_output=True, text=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('Paired alert identity or target set differs', result.stderr)
            self.assertFalse(os.path.exists(os.path.join(folder, 'benchmark-results.csv')))
            self.assertFalse(os.path.exists(os.path.join(folder, 'benchmark-paired.csv')))

    def test_config_driven_manifest_is_accepted(self):
        subset = [
            {'probability': 0.5, 'availability': 0.0, 'forwarding': 'geocast', 'runs': 1},
            {'probability': 0.5, 'availability': 0.0, 'forwarding': 'push-vndn', 'runs': 1},
        ]
        with tempfile.TemporaryDirectory() as folder:
            make_fixture(folder, cases_override=subset)
            result = subprocess.run(
                [sys.executable, SCRIPT, folder], capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            with open(os.path.join(folder, 'benchmark-results.csv'), newline='', encoding='utf-8') as source:
                rows = list(csv.DictReader(source))
            self.assertEqual(len(rows), 2)
            with open(os.path.join(folder, 'benchmark-paired.csv'), newline='', encoding='utf-8') as source:
                paired = list(csv.DictReader(source))
            self.assertEqual(len(paired), 5)


if __name__ == '__main__':
    unittest.main()
