import argparse
import csv
import math
import os
import re
import scipy
import statistics as stats
import sys
from collections import defaultdict

TRACE_NAME_RE = re.compile(
    r'^scene1-(?P<placement>one-side|both-side|middle)-d(?P<delta>[+-]?[0-9]+)'
    r'-run-(?P<run>[0-9]+)\.csv$'
)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TRACE_DIR = os.path.join(ROOT, 'trace', 'scene1')
PLACEMENT_ORDER = {'one-side': 0, 'both-side': 1, 'middle': 2}
COLLISION_REASONS = {
    'RXING',
    'BUSY_DECODING_PREAMBLE',
    'PREAMBLE_DETECTION_PACKET_SWITCH',
    'FRAME_CAPTURE_PACKET_SWITCH',
    'RECEPTION_ABORTED_BY_TX',
}
INTERFERENCE_REASONS = COLLISION_REASONS | {
    'PREAMBLE_DETECT_FAILURE',
    'L_SIG_FAILURE',
    'HT_SIG_FAILURE',
    'SIG_A_FAILURE',
    'SIG_B_FAILURE',
}
METRICS = (
    'alerts', 'pdr', 'acr', 'collision_rate', 'interference_rate',
    'alerts_with_collision', 'collision_drops', 'rxend_total', 'other_drops',
    'rsu_tx_per_alert', 'failure_rate',
)


def fail(message):
    print(message, file=sys.stderr)
    sys.exit(1)


def compute_moe(data, *, confidence=0.95):
    n = len(data)
    if n < 2:
        return math.nan
    stdev = stats.stdev(data)
    sem = stdev / math.sqrt(n)
    return scipy.stats.t.ppf((1 + confidence) / 2, df=n - 1) * sem


def empty_alert_record():
    return {
        'veh_count': 0,
        'receivers': set(),
        'rxend': 0,
        'collision': 0,
        'interference': 0,
        'other_drop': 0,
        'rsu_tx': 0,
        'vehicle_tx': 0,
    }


def analyze_alert_trace(trace_file_path):
    alert_records = {}
    with open(trace_file_path, 'r', newline='') as trace_file:
        for row in csv.DictReader(trace_file):
            event = row['event']
            name = row['name']
            if not name:
                continue
            alert = alert_records.setdefault(name, empty_alert_record())

            if event == 'send':
                alert['veh_count'] = int(row['veh_count'])
            elif event == 'recv':
                alert['receivers'].add(row['node'])
            elif event == 'rxend' and row['type'] == '1' and row['status'] == '1':
                alert['rxend'] += 1
            elif event == 'rxdrop' and row['type'] == '1' and row['status'] == '1':
                reason = row['reason']
                if reason in COLLISION_REASONS:
                    alert['collision'] += 1
                if reason in INTERFERENCE_REASONS:
                    alert['interference'] += 1
                else:
                    alert['other_drop'] += 1
            elif event == 'tx':
                if row['type'] == '2':
                    alert['rsu_tx'] += 1
                elif row['type'] == '1':
                    alert['vehicle_tx'] += 1

    alert_values = list(alert_records.values())
    alerts = len(alert_values)
    valid = [alert for alert in alert_values if alert['veh_count'] > 0]
    pdr = (stats.mean(min(100.0, 100.0 * len(alert['receivers']) / alert['veh_count'])
                      for alert in valid) if valid else math.nan)
    collision_drops = sum(alert['collision'] for alert in alert_values)
    rxend_total = sum(alert['rxend'] for alert in alert_values)
    interference_drops = sum(alert['interference'] for alert in alert_values)
    collision_denominator = collision_drops + rxend_total
    interference_denominator = interference_drops + rxend_total
    collision_rate = (100.0 * collision_drops / collision_denominator
                      if collision_denominator > 0 else math.nan)
    interference_rate = (100.0 * interference_drops / interference_denominator
                         if interference_denominator > 0 else math.nan)
    alerts_with_collision = (100.0 * sum(alert['collision'] > 0 for alert in alert_values) / alerts
                             if alerts else math.nan)
    failure_rate = (100.0 * sum(not alert['receivers'] for alert in valid) / len(valid)
                    if valid else math.nan)
    rsu_tx_per_alert = (stats.mean(alert['rsu_tx'] for alert in alert_values)
                         if alerts else math.nan)

    return {
        'alerts': alerts,
        'pdr': pdr,
        'acr': pdr,
        'collision_rate': collision_rate,
        'interference_rate': interference_rate,
        'alerts_with_collision': alerts_with_collision,
        'collision_drops': collision_drops,
        'rxend_total': rxend_total,
        'other_drops': sum(alert['other_drop'] for alert in alert_values),
        'rsu_tx_per_alert': rsu_tx_per_alert,
        'failure_rate': failure_rate,
    }


def combine_runs(run_metrics):
    combined = {'runs': len(run_metrics)}
    for metric in METRICS:
        values = [run[metric] for run in run_metrics if math.isfinite(run[metric])]
        combined[metric] = stats.mean(values) if values else math.nan
        combined[f'{metric}_moe'] = compute_moe(values)
    return combined


def format_metric(mean, margin):
    if not math.isfinite(mean):
        return 'nan'
    return f'{mean:.2f} ± {margin:.2f}'


def generate_results(trace_dir, output_path):
    groups = defaultdict(list)
    for filename in sorted(os.listdir(trace_dir)):
        path = os.path.join(trace_dir, filename)
        if not os.path.isfile(path):
            continue
        match = TRACE_NAME_RE.match(filename)
        if match:
            key = (match.group('placement'), int(match.group('delta')))
            groups[key].append(analyze_alert_trace(path))

    if not groups:
        fail(f"No scene1 alert trace CSV files found in {trace_dir}")

    rows = []
    for (placement, delta), run_metrics in groups.items():
        combined = combine_runs(run_metrics)
        rows.append([
            placement,
            str(delta),
            str(combined['runs']),
            format_metric(combined['alerts'], combined['alerts_moe']),
            format_metric(combined['pdr'], combined['pdr_moe']),
            format_metric(combined['acr'], combined['acr_moe']),
            format_metric(combined['collision_rate'], combined['collision_rate_moe']),
            format_metric(combined['interference_rate'], combined['interference_rate_moe']),
            format_metric(combined['alerts_with_collision'], combined['alerts_with_collision_moe']),
            format_metric(combined['collision_drops'], combined['collision_drops_moe']),
            format_metric(combined['rxend_total'], combined['rxend_total_moe']),
            format_metric(combined['other_drops'], combined['other_drops_moe']),
            format_metric(combined['rsu_tx_per_alert'], combined['rsu_tx_per_alert_moe']),
            format_metric(combined['failure_rate'], combined['failure_rate_moe']),
        ])

    rows.sort(key=lambda row: (PLACEMENT_ORDER[row[0]], int(row[1])))
    with open(output_path, 'w', newline='', encoding='utf-8') as result_file:
        writer = csv.writer(result_file)
        writer.writerow([
            'Placement', 'Delta (m)', 'Runs', 'Alerts', 'PDR (%)', 'ACR (%)',
            'Collision Rate (%)', 'Interference Rate (%)', 'Alerts with Collision (%)',
            'Collision Drops', 'Successful PHY Receptions', 'Other PHY Drops',
            'RSU TX per Alert', 'Failure Rate (%)',
        ])
        writer.writerows(rows)


def select_trace_folder():
    if not os.path.isdir(TRACE_DIR):
        fail(f"Trace directory not found: {TRACE_DIR}")
    candidates = []
    for name in os.listdir(TRACE_DIR):
        path = os.path.join(TRACE_DIR, name)
        if not os.path.isdir(path):
            continue
        try:
            entries = os.listdir(path)
        except OSError as error:
            fail(f"Cannot read trace folder {path}: {error}")
        if any(TRACE_NAME_RE.match(entry) and os.path.isfile(os.path.join(path, entry))
               for entry in entries):
            candidates.append(path)
    candidates.sort(key=os.path.getmtime, reverse=True)
    if not candidates:
        fail(f"No trace folders with scene1 alert CSV files found in {TRACE_DIR}")
    print("Available trace folders:")
    for index, path in enumerate(candidates, 1):
        print(f"({index}) {os.path.basename(path)}")
    while True:
        try:
            choice = input("Select folder: ").strip()
        except EOFError:
            fail("No folder selected")
        if choice.isdigit() and 1 <= int(choice) <= len(candidates):
            return candidates[int(choice) - 1]
        print(f"Invalid selection: enter a number from 1 to {len(candidates)}")


def main():
    parser = argparse.ArgumentParser(
        description="Aggregate scene1-*.csv traces and write results1.csv into that folder.")
    parser.add_argument(
        'folder', nargs='?',
        help="Folder containing scene1 alert CSV traces "
             "(omit to choose interactively from trace/scene1/)")
    args = parser.parse_args()

    if args.folder is None:
        trace_dir = select_trace_folder()
    else:
        trace_dir = os.path.abspath(os.path.expanduser(args.folder))
        if not os.path.isdir(trace_dir):
            fail(f"Not a directory: {trace_dir}")

    output_path = os.path.join(trace_dir, 'results1.csv')
    generate_results(trace_dir, output_path)
    print(f"Wrote {output_path}")


if __name__ == '__main__':
    main()
