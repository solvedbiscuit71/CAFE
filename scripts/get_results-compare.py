#!/usr/bin/env python3
"""Validate and summarize paired benchmark comparison traces."""

import argparse
import csv
import hashlib
import json
import math
import os
import re
import statistics
import sys
import tempfile
from collections import defaultdict
from decimal import Decimal, InvalidOperation

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from get_results import compute_moe

FORWARDINGS = ('geocast', 'broadcast', 'push-vndn', 'dcn-roundabout')
DELIVERY_METRICS = ('pdr_pct', 'psr_pct', 'delay_ms', 'duplicate_pct', 'failure_pct')
TX_CATEGORIES = ('data_wifi', 'data_wired', 'beacon_wifi', 'hello_wifi')
EVENTS = frozenset((
    'send', 'target', 'recv', 'rx', 'rsu_active', 'in', 'dup',
    'tx_data_wifi', 'tx_data_wired', 'tx_beacon_wifi', 'tx_hello_wifi',
))
def fail(message):
    print(message, file=sys.stderr)
    raise SystemExit(1)


def fmt(value):
    return ('%.10f' % value).rstrip('0').rstrip('.') or '0'


def finite_number(value, description):
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        fail(f"Invalid benchmark manifest: {description} must be a finite number")
    return float(value)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def safe_artifact_path(folder, relative):
    if not isinstance(relative, str) or os.path.isabs(relative):
        fail(f"Invalid artifact path in benchmark.json: {relative!r}")
    path = os.path.abspath(os.path.join(folder, relative))
    if os.path.commonpath((os.path.abspath(folder), path)) != os.path.abspath(folder):
        fail(f"Artifact escapes benchmark folder: {relative}")
    return path


def load_manifest(folder):
    manifest_path = os.path.join(folder, 'benchmark.json')
    try:
        with open(manifest_path, 'r', encoding='utf-8') as source:
            manifest = json.load(source)
    except (OSError, json.JSONDecodeError) as error:
        fail(f"Cannot read valid benchmark manifest {manifest_path}: {error}")
    if not isinstance(manifest, dict) or isinstance(manifest.get('schema_version'), bool) \
            or manifest.get('schema_version') != 1:
        fail("Invalid benchmark.json: unsupported schema_version")
    cases = manifest.get('cases')
    if not isinstance(cases, list) or not cases:
        fail("Invalid benchmark.json: cases must be a nonempty array")
    case_keys = set()
    for index, case in enumerate(cases):
        if not isinstance(case, dict) or set(case) != {
            'probability', 'availability', 'forwarding', 'runs'
        }:
            fail(f"Invalid benchmark.json: cases[{index}] has the wrong shape")
        probability = finite_number(case['probability'], f'cases[{index}].probability')
        availability = finite_number(case['availability'], f'cases[{index}].availability')
        forwarding = case['forwarding']
        runs = case['runs']
        if not 0.0 < probability <= 1.0:
            fail(f"Invalid benchmark.json: cases[{index}].probability must be in (0,1]")
        if not 0.0 <= availability <= 1.0:
            fail(f"Invalid benchmark.json: cases[{index}].availability must be in [0,1]")
        if forwarding not in FORWARDINGS:
            fail(f"Invalid benchmark.json: unsupported forwarding {forwarding!r}")
        if isinstance(runs, bool) or not isinstance(runs, int) or runs < 1:
            fail(f"Invalid benchmark.json: cases[{index}].runs must be >= 1")
        key = (fmt(probability), fmt(availability), forwarding)
        if key in case_keys:
            fail(f"Invalid benchmark.json: duplicate case {key}")
        if forwarding == 'dcn-roundabout' and availability != 0.0:
            fail("Invalid benchmark.json: dcn-roundabout requires availability 0")
        case_keys.add(key)
    if any(isinstance(manifest.get(key), bool) for key in ('requested_seed', 'run_seed_base')) \
            or manifest.get('requested_seed') != 1 or manifest.get('run_seed_base') != 46:
        fail("Invalid benchmark.json: fixed seed contract does not match")
    if (
        any(isinstance(manifest.get(key), bool) for key in ('start_time', 'stop_time', 'threshold'))
        or manifest.get('start_time') != 60
        or manifest.get('stop_time') != 120
        or manifest.get('threshold') != 0.5
    ):
        fail("Invalid benchmark.json: timing or alert threshold does not match")
    if manifest.get('availability_semantics') != 'nominal requested RSU activation probability':
        fail("Invalid benchmark.json: availability must be labeled as nominal")
    if not isinstance(manifest.get('sumo_version'), str) or not manifest['sumo_version']:
        fail("Invalid benchmark.json: missing or invalid sumo_version")
    if not isinstance(manifest.get('source_revision'), str) or not manifest['source_revision']:
        fail("Invalid benchmark.json: missing or invalid source_revision")
    if not isinstance(manifest.get('source_dirty'), bool):
        fail("Invalid benchmark.json: missing or invalid source_dirty")
    input_hashes = manifest.get('input_hashes')
    if not isinstance(input_hashes, dict) or set(input_hashes) != {
        'scene_binary', 'sumo_config', 'sumo_network'
    }:
        fail("Invalid benchmark.json: input_hashes must record the binary, SUMO config, and network")
    expected_input_paths = {
        'scene_binary': 'build/scratch/scene-compare',
        'sumo_config': 'sumo/scene/scene.sumocfg',
        'sumo_network': 'sumo/scene/scene.net.xml',
    }
    for name, item in input_hashes.items():
        if (
            not isinstance(item, dict)
            or set(item) != {'path', 'sha256'}
            or not re.fullmatch(r'[0-9a-f]{64}', str(item['sha256']))
        ):
            fail(f"Invalid benchmark.json: malformed input hash for {name}")
        if item['path'] != expected_input_paths[name]:
            fail(f"Invalid benchmark.json: unexpected input path for {name}")

    artifacts = manifest.get('artifacts')
    expected_artifacts = {
        ('route', fmt(case['probability']), None) for case in cases
    }
    expected_artifacts.update(
        ('mobility', fmt(case['probability']), run)
        for case in cases for run in range(1, case['runs'] + 1)
    )
    seen_artifacts = set()
    if not isinstance(artifacts, list):
        fail("Invalid benchmark.json: artifacts must be an array")
    for artifact in artifacts:
        if not isinstance(artifact, dict):
            fail("Invalid benchmark.json: artifact entry must be an object")
        kind = artifact.get('kind')
        probability = artifact.get('probability')
        run = artifact.get('run')
        key = (kind, fmt(finite_number(probability, 'artifact.probability')),
               run if kind == 'mobility' else None)
        if key not in expected_artifacts or key in seen_artifacts:
            fail(f"Invalid benchmark.json: unexpected or duplicate artifact {key}")
        if kind == 'mobility' and (isinstance(run, bool) or not isinstance(run, int)):
            fail("Invalid benchmark.json: invalid mobility run number")
        if kind == 'route' and 'run' in artifact:
            fail("Invalid benchmark.json: route artifact must not have a run number")
        if not isinstance(artifact.get('path'), str) \
                or not re.fullmatch(r'[0-9a-f]{64}', str(artifact.get('sha256', ''))):
            fail("Invalid benchmark.json: malformed artifact path/hash")
        artifact_path = safe_artifact_path(folder, artifact['path'])
        if not os.path.isfile(artifact_path) or sha256(artifact_path) != artifact['sha256']:
            fail(f"Archived artifact missing or hash mismatch: {artifact['path']}")
        expected_name = (f"routes-p-{fmt(float(probability))}.rou.xml" if kind == 'route'
                         else f"mobility-p-{fmt(float(probability))}-run-{run}.tcl")
        if artifact['path'] != expected_name:
            fail(f"Unexpected archived artifact name: {artifact['path']}")
        seen_artifacts.add(key)
    if seen_artifacts != expected_artifacts:
        fail("Invalid benchmark.json: archived route/mobility artifacts are incomplete")
    return manifest


def parse_time_ns(value, path, line_number):
    try:
        seconds = Decimal(value)
    except InvalidOperation:
        fail(f"Invalid timestamp at {path}:{line_number}")
    if not seconds.is_finite() or seconds < 0:
        fail(f"Invalid timestamp at {path}:{line_number}")
    nanoseconds = seconds * Decimal(1_000_000_000)
    if nanoseconds != nanoseconds.to_integral_value():
        fail(f"Timestamp has finer than nanosecond precision at {path}:{line_number}")
    return int(nanoseconds)


def parse_trace(path, expected_active):
    sends = {}
    targets = defaultdict(set)
    receipts = defaultdict(dict)
    rx_seen = set()
    rx_count = 0
    rx_duplicates = 0
    tx_packets = {category: 0 for category in TX_CATEGORIES}
    tx_bytes = {category: 0 for category in TX_CATEGORIES}
    active_ids = []

    try:
        source = open(path, 'r', encoding='utf-8', newline='')
    except OSError as error:
        fail(f"Cannot read trace {path}: {error}")
    with source:
        for line_number, raw_line in enumerate(source, 1):
            row = raw_line.rstrip('\r\n').split(',')
            if len(row) != 5:
                fail(f"Malformed five-column trace row at {path}:{line_number}")
            event, time_text, node_text, name, payload_text = row
            if event not in EVENTS:
                fail(f"Unknown trace event {event!r} at {path}:{line_number}")
            time_ns = parse_time_ns(time_text, path, line_number)
            try:
                node = int(node_text)
                payload = int(payload_text)
            except ValueError:
                fail(f"Invalid node or payload at {path}:{line_number}")
            if node < 0 or payload < 0 or not name:
                fail(f"Invalid node, payload, or name at {path}:{line_number}")

            if event == 'rsu_active':
                if name != '-' or payload != 0 or node in active_ids:
                    fail(f"Invalid or duplicate rsu_active row at {path}:{line_number}")
                active_ids.append(node)
            elif event == 'send':
                if name in sends:
                    fail(f"Duplicate send for alert {name!r} at {path}:{line_number}")
                sends[name] = {'time_ns': time_ns, 'source': node, 'generated_count': payload}
            elif event == 'target':
                if name not in sends or node == sends[name]['source'] or payload != 0 \
                        or time_ns < sends[name]['time_ns']:
                    fail(f"Invalid target row at {path}:{line_number}")
                if node in targets[name]:
                    fail(f"Duplicate target row for {name!r}, node {node}")
                targets[name].add(node)
            elif event == 'recv':
                if name not in sends or payload != 0 \
                        or time_ns < sends[name]['time_ns']:
                    fail(f"Invalid receipt row at {path}:{line_number}")
                if node in targets[name] \
                        and time_ns - sends[name]['time_ns'] <= 100_000_000 \
                        and (node not in receipts[name] or time_ns < receipts[name][node]):
                    receipts[name][node] = time_ns
            elif event == 'rx':
                if name not in sends or payload != 0 \
                        or time_ns < sends[name]['time_ns']:
                    fail(f"Invalid network reception row at {path}:{line_number}")
                rx_count += 1
                key = (node, name)
                if key in rx_seen:
                    rx_duplicates += 1
                else:
                    rx_seen.add(key)
            elif event in ('in', 'dup'):
                continue
            else:
                category = event.removeprefix('tx_')
                if category not in tx_packets:
                    fail(f"Invalid transmission event at {path}:{line_number}")
                tx_packets[category] += 1
                tx_bytes[category] += payload

    active_ids.sort()
    expected_active = sorted(expected_active)
    if active_ids != expected_active:
        fail(f"Active RSU trace rows do not match benchmark.json for {os.path.basename(path)}")
    if len(active_ids) != len(set(active_ids)):
        fail(f"Duplicate RSU ID in {os.path.basename(path)}")

    scored_names = [name for name in sends if targets[name]]
    pdr_per_alert = []
    psr_per_alert = []
    alert_delays = []
    failed = 0
    delivered_alerts = 0
    target_pairs = 0
    for name in scored_names:
        target_nodes = targets[name]
        first_receipts = receipts[name]
        target_pairs += len(target_nodes)
        delivered = [node for node in target_nodes if node in first_receipts]
        delivered_alerts += bool(delivered)
        if not delivered:
            failed += 1
        pdr_per_alert.append(100.0 * len(delivered) / len(target_nodes))
        timely = sum(
            first_receipts[node] - sends[name]['time_ns'] <= 10_000_000
            for node in delivered
        )
        psr_per_alert.append(100.0 * timely / len(target_nodes))
        if delivered:
            alert_delays.append(statistics.mean(
                first_receipts[node] - sends[name]['time_ns'] for node in delivered
            ) / 1_000_000.0)

    generated = len(sends)
    if generated == 0:
        fail(f"Trace contains no generated alerts: {os.path.basename(path)}")
    metrics = {
        'pdr_pct': statistics.mean(pdr_per_alert) if pdr_per_alert else math.nan,
        'psr_pct': statistics.mean(psr_per_alert) if psr_per_alert else math.nan,
        'delay_ms': statistics.mean(alert_delays) if alert_delays else math.nan,
        'duplicate_pct': (100.0 * rx_duplicates / rx_count if rx_count else math.nan),
        'failure_pct': (100.0 * failed / len(scored_names) if scored_names else math.nan),
    }
    for category in TX_CATEGORIES:
        metrics[f'tx_{category}_packets_per_alert'] = (
            tx_packets[category] / generated if generated else math.nan
        )
        metrics[f'tx_{category}_ndn_bytes_per_alert'] = (
            tx_bytes[category] / generated if generated else math.nan
        )
    return {
        'metrics': metrics,
        'generated_alerts': generated,
        'scored_alerts': len(scored_names),
        'target_pairs': target_pairs,
        'delivered_alerts': delivered_alerts,
        'active_rsus': len(active_ids),
        'active_ids': active_ids,
        'alert_signature': {
            name: (send['time_ns'], send['source'], frozenset(targets[name]))
            for name, send in sends.items()
        },
    }


def load_and_validate_traces(folder, manifest):
    case_runs = {
        (fmt(case['probability']), fmt(case['availability']), case['forwarding']): case['runs']
        for case in manifest['cases']
    }
    expected_keys = {
        key + (run,)
        for key, runs in case_runs.items() for run in range(1, runs + 1)
    }
    expected = {}
    trace_entries = manifest.get('trace_files')
    if not isinstance(trace_entries, list):
        fail("Invalid benchmark.json: trace_files must be an array")
    for entry in trace_entries:
        if not isinstance(entry, dict):
            fail("Invalid benchmark.json: trace_files entries must be objects")
        probability = finite_number(entry.get('probability'), 'trace probability')
        availability = finite_number(entry.get('availability'), 'trace availability')
        forwarding = entry.get('forwarding')
        run = entry.get('run')
        if forwarding not in FORWARDINGS or isinstance(run, bool) or not isinstance(run, int) \
                or run < 1:
            fail("Invalid benchmark.json: invalid trace forwarding or run")
        key = (fmt(probability), fmt(availability), forwarding, run)
        if key[:3] not in case_runs or run > case_runs[key[:3]]:
            fail(f"Trace key is not declared by benchmark.json cases: {key}")
        if key in expected:
            fail(f"Duplicate trace key in benchmark.json: {key}")
        expected_name = f"b-{forwarding}-p-{key[0]}-a-{key[1]}-run-{run}.csv"
        if entry.get('path') != expected_name or not re.fullmatch(
            r'[0-9a-f]{64}', str(entry.get('sha256', ''))
        ):
            fail(f"Malformed trace path or hash in benchmark.json for {key}")
        if isinstance(entry.get('rng_seed'), bool) or entry.get('rng_seed') != 1 \
                or isinstance(entry.get('rng_run'), bool) or entry.get('rng_run') != 46 + run:
            fail(f"Invalid fixed RNG streams in benchmark.json for {key}")
        active = entry.get('active_rsus')
        if not isinstance(active, list) or any(
            isinstance(node, bool) or not isinstance(node, int) or node < 0 for node in active
        ) or active != sorted(set(active)):
            fail(f"Invalid active RSU mask in benchmark.json for {key}")
        expected[key] = entry

    if set(expected) != expected_keys:
        fail("Invalid benchmark.json: trace_files do not cover every declared case and run")

    actual_b_files = {
        name for name in os.listdir(folder)
        if name.startswith('b-') and name.endswith('.csv')
    }
    expected_files = {entry['path'] for entry in expected.values()}
    if actual_b_files != expected_files:
        missing = sorted(expected_files - actual_b_files)
        extra = sorted(actual_b_files - expected_files)
        fail(f"Benchmark CSV set mismatch; missing={missing}, unexpected={extra}")

    results = {}
    masks = {}
    for key, entry in expected.items():
        trace_path = safe_artifact_path(folder, entry['path'])
        if not os.path.isfile(trace_path) or sha256(trace_path) != entry['sha256']:
            fail(f"Trace missing or hash mismatch: {entry['path']}")
        mask_key = (key[0], key[3], key[1])
        prior = masks.setdefault(mask_key, entry['active_rsus'])
        if prior != entry['active_rsus']:
            fail(f"Active RSU mask differs between forwarding cases for {mask_key}")
        results[key] = parse_trace(trace_path, entry['active_rsus'])

    masks_by_run = {}
    signatures_by_run = {}
    for key, record in results.items():
        probability, availability, forwarding, run = key
        masks_by_run.setdefault((probability, run), {})[float(availability)] = set(record['active_ids'])
        signatures_by_run.setdefault((probability, run), []).append(record['alert_signature'])
    for key, availability_masks in masks_by_run.items():
        probability, run = key
        expected_availabilities = {
            float(availability)
            for (case_probability, availability, _forwarding), runs in case_runs.items()
            if case_probability == probability and run <= runs
        }
        if set(availability_masks) != expected_availabilities:
            fail(f"Incomplete RSU availability masks for probability/run {key}")
        ordered = sorted(availability_masks)
        for index, lower in enumerate(ordered):
            for upper in ordered[index + 1:]:
                if not availability_masks[lower] <= availability_masks[upper]:
                    fail(f"RSU masks are not nested by availability for probability/run {key}")
    for key, signatures in signatures_by_run.items():
        if any(signature != signatures[0] for signature in signatures[1:]):
            fail(f"Paired alert identity or target set differs for probability/run {key}")
    return results


def metric_names():
    names = list(DELIVERY_METRICS)
    for category in TX_CATEGORIES:
        names.extend((f'tx_{category}_packets_per_alert',
                      f'tx_{category}_ndn_bytes_per_alert'))
    return names


def number(value):
    return 'nan' if not math.isfinite(value) else format(value, '.10g')


def cell_rows(manifest, run_results):
    rows = []
    cases = sorted(manifest['cases'], key=lambda case: (
        float(case['probability']), case['forwarding'], float(case['availability'])
    ))
    for case in cases:
        p = float(case['probability'])
        availability = float(case['availability'])
        forwarding = case['forwarding']
        run_count = case['runs']
        records = [run_results[(fmt(p), fmt(availability), forwarding, run)]
                   for run in range(1, run_count + 1)]
        row = [fmt(p), fmt(availability), forwarding, str(run_count)]
        counts = [record['active_rsus'] for record in records]
        row.append(';'.join(str(count) for count in counts))
        for key in ('generated_alerts', 'scored_alerts', 'target_pairs', 'delivered_alerts'):
            row.append(str(sum(record[key] for record in records)))
        for metric in metric_names():
            values = [record['metrics'][metric] for record in records
                      if math.isfinite(record['metrics'][metric])]
            mean = statistics.mean(values) if values else math.nan
            row.extend((number(mean), number(compute_moe(values)), str(len(values))))
        rows.append(row)
    headers = [
        'probability', 'availability', 'forwarding', 'runs', 'active_rsus',
        'generated_alerts', 'scored_alerts', 'target_pairs', 'delivered_alerts',
    ]
    for metric in metric_names():
        headers.extend((metric, f'{metric}_moe', f'{metric}_n'))
    return headers, rows


def paired_rows(manifest, run_results):
    contrasts = (
        ('geocast', 0.0, 'broadcast', 0.0),
        ('geocast', 0.0, 'push-vndn', 0.0),
        ('geocast', 0.0, 'dcn-roundabout', 0.0),
        ('geocast', 0.5, 'geocast', 0.0),
        ('geocast', 1.0, 'geocast', 0.0),
        ('geocast', 1.0, 'push-vndn', 1.0),
    )
    rows = []
    cases = {
        (fmt(case['probability']), fmt(case['availability']), case['forwarding']): case['runs']
        for case in manifest['cases']
    }
    probabilities = sorted({float(case['probability']) for case in manifest['cases']})
    for probability in probabilities:
        for left_forwarding, left_availability, right_forwarding, right_availability in contrasts:
            left_key = (fmt(probability), fmt(left_availability), left_forwarding)
            right_key = (fmt(probability), fmt(right_availability), right_forwarding)
            if left_key not in cases or right_key not in cases:
                continue
            paired_runs = min(cases[left_key], cases[right_key])
            for metric in DELIVERY_METRICS:
                deltas = []
                for run in range(1, paired_runs + 1):
                    left = run_results[(fmt(probability), fmt(left_availability), left_forwarding, run)]['metrics'][metric]
                    right = run_results[(fmt(probability), fmt(right_availability), right_forwarding, run)]['metrics'][metric]
                    if math.isfinite(left) and math.isfinite(right):
                        deltas.append(left - right)
                mean = statistics.mean(deltas) if deltas else math.nan
                rows.append([
                    fmt(probability), left_forwarding, fmt(left_availability),
                    right_forwarding, fmt(right_availability), metric,
                    str(len(deltas)), number(mean), number(compute_moe(deltas)),
                ])
    return [
        'probability', 'left_forwarding', 'left_availability',
        'right_forwarding', 'right_availability', 'metric', 'pairs', 'mean_delta', 'moe',
    ], rows


def publish_csv_pair(folder, outputs):
    temporaries = []
    try:
        for name, headers, rows in outputs:
            fd, path = tempfile.mkstemp(prefix='.benchmark-', suffix='.csv', dir=folder)
            temporaries.append((path, os.path.join(folder, name)))
            with os.fdopen(fd, 'w', encoding='utf-8', newline='') as output:
                writer = csv.writer(output, lineterminator='\n')
                writer.writerow(headers)
                writer.writerows(rows)
        for temporary, destination in temporaries:
            os.replace(temporary, destination)
    finally:
        for temporary, _ in temporaries:
            if os.path.exists(temporary):
                os.remove(temporary)


def main():
    parser = argparse.ArgumentParser(
        description='Validate benchmark.json and summarize paired roundabout comparison traces.'
    )
    parser.add_argument('folder', help='benchmark folder containing benchmark.json and b-*.csv')
    args = parser.parse_args()
    folder = os.path.abspath(os.path.expanduser(args.folder))
    if not os.path.isdir(folder):
        fail(f"Not a directory: {folder}")
    manifest = load_manifest(folder)
    results = load_and_validate_traces(folder, manifest)
    cells = cell_rows(manifest, results)
    paired = paired_rows(manifest, results)
    publish_csv_pair(folder, (
        ('benchmark-results.csv', *cells),
        ('benchmark-paired.csv', *paired),
    ))
    print(f"Wrote {os.path.join(folder, 'benchmark-results.csv')}")
    print(f"Wrote {os.path.join(folder, 'benchmark-paired.csv')}")


if __name__ == '__main__':
    main()
