import re
import os
import math
import scipy
from collections import defaultdict
import statistics as stats

# an alert is considered satisfiable if delay is less than 10ms
LOG_NAME_RE = re.compile(r'^g-(?P<geocast>[01])-p-(?P<probability>[0-9.]+)-d-(?P<degradation>[0-9.]+)-run-(?P<run>[0-9]+)\.log$')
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

def analyze_ns3_logs(log_file_path, *, verbose=False):
    # alert_data[name] = {'start_time': float, 'veh_count': int, 'receivers': set(), 'delays': []}
    alert_data = {}

    # params
    duplicate_drops = 0
    incoming_alerts = 0

    # Regex patterns
    producer_re = re.compile(r"\+(?P<time>[\d\.]+)s\s+(?P<node>\d+)\s+ndn\.RandomAlertProducer.*Send alert=(?P<name>\S+)\s+vehCount=(?P<vc>\d+)")
    consumer_re = re.compile(r"\+(?P<time>[\d\.]+)s\s+(?P<node>\d+)\s+ndn\.AlertConsumer.*Received alert:\s+(?P<name>\S+)")
    dup_drop_re = re.compile(r"\+(?P<time>[\d\.]+)s\s+(?P<node>\d+)\s+caf\.Forwarder:AlertVehicleHandler\(\):\s+\[DEBUG\]\s+in=\(\d+,\d+\)\s+alert=(?P<name>/alert/emergency\S+)\s+decision=drop because duplicate alert")
    incoming_alert_re = re.compile(r"\+(?P<time>[\d\.]+)s\s+(?P<node>\d+)\s+caf\.Forwarder:OnIncomingAlert\(\):\s+\[(?P<level>\w+)\]\s+in=(?P<face>\d+)\s+alert=(?P<name>/alert/emergency\S+)")
    
    with open(log_file_path, 'r') as f:
        for line in f:
            # if producer
            if p_match := producer_re.search(line):
                name = p_match.group('name')
                alert_data[name] = {
                    'start_time': float(p_match.group('time')),
                    'veh_count': int(p_match.group('vc')),
                    'receivers': set(),
                    'satisified_receivers': set(),
                    'delays': []
                }

            # if consumer
            elif c_match := consumer_re.search(line):
                name = c_match.group('name')
                curr_time = float(c_match.group('time'))
                node_id = c_match.group('node')
                
                if name in alert_data:
                    # Only count unique receivers for PDR
                    if node_id not in alert_data[name]['receivers']:
                        alert_data[name]['receivers'].add(node_id)
                        # Calculate delay for this specific receiver (in seconds)
                        delay = curr_time - alert_data[name]['start_time']
                        delay_in_ms = delay * 1000

                        if delay_in_ms <= REQUIRED_DELAY_IN_MS:
                            alert_data[name]['satisified_receivers'].add(node_id)

                        alert_data[name]['delays'].append(delay)

            # incoming alert
            elif incoming_alert_re.search(line):
                incoming_alerts += 1

            # duplicate alert
            elif dup_drop_re.search(line):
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
    
def generate_results(filename):
    groups = defaultdict(list)
    for log_filename in sorted(os.listdir('log')):
        match = LOG_NAME_RE.match(log_filename)
        if not match:
            print(f"Skipping {log_filename}: expected g-<0|1>-p-<probability>-d-<degradation>-run-<run>.log")
            continue

        key = (match.group('geocast'), match.group('probability'), match.group('degradation'))
        groups[key].append(analyze_ns3_logs(os.path.join('log', log_filename)))

    report = []
    for (geocast, probability, degradation), run_metrics in groups.items():
        combined = combine_runs(run_metrics)
        values = (
            f"{combined['pdr']:.2f} ± {combined['pdr_moe']:.2f},"
            f"{combined['psr']:.2f} ± {combined['psr_moe']:.2f},"
            f"{combined['delay']:.3f} ± {combined['delay_moe']:.3f},"
            f"{combined['duplicate_rate']:.2f},"
            f"{combined['failure_rate']:.2f}"
        )
        forwarding = 'geocast' if geocast == '1' else 'broadcast'
        degradation_percent = f"{float(degradation) * 100:g}"
        report.append([probability, degradation_percent, forwarding, str(combined['runs']), values])

    report.sort(key=lambda entry: (float(entry[0]), -float(entry[1]), entry[2] != 'broadcast'))

    with open(filename, 'w') as file:
        file.write('Probability,Degradation (%),Forwarding,Runs,PDR (%),PSR (%),Delay (ms),Duplicate Rate (%),Failure Rate (%)\n')
        for entry in report:
            file.write(','.join(entry) + '\n')

if __name__ == "__main__":
    generate_results('results.csv')
