import re
import argparse
import importlib.util
import os
import math
import sys
import scipy
from collections import defaultdict
import statistics as stats

# an alert is considered satisfiable if delay is less than 10ms
TRACE_NAME_RE = re.compile(
    r'^g-(?P<geocast>[01])-p-(?P<probability>[0-9.]+)'
    r'-a-(?P<availability>[0-9.]+)-run-(?P<run>[0-9]+)\.csv$'
)
BENCHMARK_TRACE_NAME_RE = re.compile(
    r'^b-(?P<forwarding>geocast|broadcast|push-vndn)-p-(?P<probability>[0-9.]+)'
    r'-a-(?P<availability>[0-9.]+)-run-(?P<run>[0-9]+)\.csv$'
)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TRACE_DIR = os.path.join(ROOT, 'trace', 'scene')


def fail(message):
    print(message, file=sys.stderr)
    sys.exit(1)
REQUIRED_DELAY_IN_MS = 10

def compute_moe(data, *, confidence=0.95):
    n = len(data)
    if n < 2:
        return math.nan

    stdev = stats.stdev(data)  # sample standard deviation (uses n-1)

    # Standard error of the mean
    sem = stdev / math.sqrt(n)

    # t critical value for the requested confidence, df = n-1
    t_crit = scipy.stats.t.ppf((1 + confidence) / 2, df=n-1)

    margin_of_error = t_crit * sem
    return margin_of_error

def analyze_alert_trace(trace_file_path, *, verbose=False):
    # alert_data[name] = {'start_time': float, 'veh_count': int, 'receivers': set(), 'delays': []}
    alert_data = {}

    # params
    duplicate_drops = 0
    incoming_alerts = 0

    with open(trace_file_path, 'r') as f:
        for line in f:
            parts = line.rstrip('\n').split(',')
            if len(parts) != 5:
                continue
            event, time_s, node, name, veh_count = parts

            if event == 'send':
                alert_data[name] = {
                    'start_time': float(time_s),
                    'veh_count': int(veh_count),
                    'receivers': set(),
                    'satisified_receivers': set(),
                    'delays': []
                }
            elif event == 'recv':
                if name in alert_data:
                    if node in alert_data[name]['receivers']:
                        continue
                    alert_data[name]['receivers'].add(node)
                    delay = float(time_s) - alert_data[name]['start_time']
                    if delay * 1000 <= REQUIRED_DELAY_IN_MS:
                        alert_data[name]['satisified_receivers'].add(node)
                    alert_data[name]['delays'].append(delay)
            elif event == 'in':
                incoming_alerts += 1
            elif event == 'dup':
                duplicate_drops += 1

    total_packets = len(alert_data)
    valid_alerts = 0
    excluded_alerts = 0
    failed_packets = 0

    if verbose:
        print(f"{'Alert Name':<40} | {'PDR (%)':<10} | {'PSR (%)':<10} | {'Avg Delay (ms)':<15}")
        print("-" * 75)

    pdr_values = []
    psr_values = []
    delay_values = []

    for name, data in alert_data.items():
        if data['veh_count'] <= 0:
            excluded_alerts += 1
            continue

        valid_alerts += 1

        # PDR / PSR: zero-receiver alerts stay in the sample as 0%.
        pdr = min((len(data['receivers']) / data['veh_count']) * 100, 100)
        psr = min((len(data['satisified_receivers']) / data['veh_count']) * 100, 100)
        pdr_values.append(pdr)
        psr_values.append(psr)

        if len(data['receivers']) == 0:
            failed_packets += 1

        # Delay is defined only when at least one receiver got the alert.
        if data['delays']:
            avg_delay = sum(data['delays']) / len(data['delays']) * 1000
            delay_values.append(avg_delay)
        else:
            avg_delay = math.nan

        if verbose:
            print(f"{name[:40]:<40} | {pdr:<10.2f} | {psr:<10.2f} | {avg_delay:<15.4f}")

    failure_rate = (failed_packets / valid_alerts) * 100 if valid_alerts > 0 else math.nan
    duplicate_rate = (duplicate_drops / incoming_alerts) * 100 if incoming_alerts > 0 else math.nan

    pdr_mean = stats.mean(pdr_values) if pdr_values else math.nan
    psr_mean = stats.mean(psr_values) if psr_values else math.nan
    delay_mean = stats.mean(delay_values) if delay_values else math.nan

    if verbose:
        print("\n" + "="*30)
        print(f"SUMMARY METRICS")
        print("="*30)
        print(f"Total Unique Packets Sent: {total_packets}")
        print(f"Excluded Alerts (vehCount=0): {excluded_alerts}")
        print(f"Valid Alerts:              {valid_alerts}")
        print(f"Global Failure Rate:       {failure_rate:.2f}%")
        print(f"Global Duplicate Rate:     {duplicate_rate:.2f}%")
        print(f"PDR:                       {pdr_mean:.2f}% ± {compute_moe(pdr_values):.2f}%")
        print(f"PSR:                       {psr_mean:.2f}% ± {compute_moe(psr_values):.2f}%")
        print(f"Delay (Mean ± CI):         {delay_mean:.4f} ms ± {compute_moe(delay_values):.4f} ms")
        print("="*30)

    return {
        'pdr': pdr_mean,
        'psr': psr_mean,
        'delay': delay_mean,
        'duplicate_rate': duplicate_rate,
        'failure_rate': failure_rate,
    }

def combine_runs(run_metrics):
    # Each log is one independent replication. Average run-level statistics and
    # use the between-run sample variance for the CI. Do not pool alert samples
    # across runs: alerts in one run share a simulation realization and are correlated.
    combined = {'runs': len(run_metrics)}
    for metric in ('pdr', 'psr', 'delay', 'duplicate_rate', 'failure_rate'):
        values = [m[metric] for m in run_metrics if math.isfinite(m[metric])]
        combined[metric] = stats.mean(values) if values else math.nan
        combined[f'{metric}_moe'] = compute_moe(values)
    return combined


def load_comparison_parser():
    parser_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'get_results-compare.py')
    spec = importlib.util.spec_from_file_location('_get_results_compare', parser_path)
    if spec is None or spec.loader is None:
        fail(f"Cannot load comparison parser: {parser_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def generate_benchmark_results(trace_dir, filename):
    comparison = load_comparison_parser()
    manifest = comparison.load_manifest(trace_dir)
    run_results = comparison.load_and_validate_traces(trace_dir, manifest)
    report = []

    for case in manifest['cases']:
        probability = comparison.fmt(case['probability'])
        availability = comparison.fmt(case['availability'])
        forwarding = case['forwarding']
        run_metrics = []
        for run in range(1, case['runs'] + 1):
            metrics = run_results[(probability, availability, forwarding, run)]['metrics']
            run_metrics.append({
                'pdr': metrics['pdr_pct'],
                'psr': metrics['psr_pct'],
                'delay': metrics['delay_ms'],
                'duplicate_rate': metrics['duplicate_pct'],
                'failure_rate': metrics['failure_pct'],
            })

        combined = combine_runs(run_metrics)
        values = (
            f"{combined['pdr']:.2f} ± {combined['pdr_moe']:.2f},"
            f"{combined['psr']:.2f} ± {combined['psr_moe']:.2f},"
            f"{combined['delay']:.3f} ± {combined['delay_moe']:.3f},"
            f"{combined['duplicate_rate']:.2f},"
            f"{combined['failure_rate']:.2f}"
        )
        availability_percent = f"{float(availability) * 100:g}"
        report.append([
            probability, availability_percent, forwarding,
            str(combined['runs']), values,
        ])

    forwarding_order = {'broadcast': 0, 'geocast': 1, 'push-vndn': 2}
    report.sort(key=lambda entry: (
        float(entry[0]), float(entry[1]), forwarding_order[entry[2]]
    ))
    with open(filename, 'w') as file:
        file.write('Probability,Availability (%),Forwarding,Runs,PDR (%),PSR (%),Delay (ms),Duplicate Rate (%),Failure Rate (%)\n')
        for entry in report:
            file.write(','.join(entry) + '\n')
    
def generate_results(trace_dir, filename):
    if os.path.isfile(os.path.join(trace_dir, 'benchmark.json')):
        generate_benchmark_results(trace_dir, filename)
        return

    if any(
        BENCHMARK_TRACE_NAME_RE.match(name)
        for name in os.listdir(trace_dir)
    ):
        fail(f"Benchmark b-*.csv traces require benchmark.json in {trace_dir}")

    groups = defaultdict(list)
    for trace_filename in sorted(os.listdir(trace_dir)):
        trace_path = os.path.join(trace_dir, trace_filename)
        if not os.path.isfile(trace_path):
            continue
        if os.path.abspath(trace_path) == os.path.abspath(filename):
            continue
        match = TRACE_NAME_RE.match(trace_filename)
        if not match:
            if trace_filename.lower().endswith('.csv'):
                print(f"Skipping {trace_filename}: expected g-<0|1>-p-<probability>-a-<availability>-run-<run>.csv")
            continue

        key = (match.group('geocast'), match.group('probability'), match.group('availability'))
        groups[key].append(analyze_alert_trace(trace_path))

    if not groups:
        fail(f"No alert trace CSV files found in {trace_dir}")

    report = []
    for (geocast, probability, availability), run_metrics in groups.items():
        combined = combine_runs(run_metrics)
        values = (
            f"{combined['pdr']:.2f} ± {combined['pdr_moe']:.2f},"
            f"{combined['psr']:.2f} ± {combined['psr_moe']:.2f},"
            f"{combined['delay']:.3f} ± {combined['delay_moe']:.3f},"
            f"{combined['duplicate_rate']:.2f},"
            f"{combined['failure_rate']:.2f}"
        )
        forwarding = 'geocast' if geocast == '1' else 'broadcast'
        availability_percent = f"{float(availability) * 100:g}"
        report.append([probability, availability_percent, forwarding, str(combined['runs']), values])

    report.sort(key=lambda entry: (float(entry[0]), float(entry[1]), entry[2] != 'broadcast'))

    with open(filename, 'w') as file:
        file.write('Probability,Availability (%),Forwarding,Runs,PDR (%),PSR (%),Delay (ms),Duplicate Rate (%),Failure Rate (%)\n')
        for entry in report:
            file.write(','.join(entry) + '\n')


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
        has_legacy_traces = any(
            TRACE_NAME_RE.match(entry) and os.path.isfile(os.path.join(path, entry))
            for entry in entries
        )
        has_benchmark_traces = os.path.isfile(os.path.join(path, 'benchmark.json')) and any(
            BENCHMARK_TRACE_NAME_RE.match(entry) and os.path.isfile(os.path.join(path, entry))
            for entry in entries
        )
        if has_legacy_traces or has_benchmark_traces:
            candidates.append(path)
    candidates.sort(key=os.path.getmtime, reverse=True)
    if not candidates:
        fail(f"No trace folders with alert CSV files found in {TRACE_DIR}")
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
        description="Aggregate scene alert traces and write results.csv into that folder."
    )
    parser.add_argument(
        'folder', nargs='?',
        help="Folder containing legacy g-*.csv traces or benchmark.json with b-*.csv traces "
             "(omit to choose interactively from trace/scene/ subfolders)",
    )
    args = parser.parse_args()

    if args.folder is None:
        trace_dir = select_trace_folder()
    else:
        trace_dir = os.path.abspath(os.path.expanduser(args.folder))
        if not os.path.isdir(trace_dir):
            fail(f"Not a directory: {trace_dir}")

    output_path = os.path.join(trace_dir, 'results.csv')
    generate_results(trace_dir, output_path)
    print(f"Wrote {output_path}")


if __name__ == "__main__":
    main()
