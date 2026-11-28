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

def analyze_ns3_logs(log_file_path, geocast, probability, degradation, run, *, verbose=False):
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
    failed_packets = 0
    results = []

    if verbose:
        print(f"{'Alert Name':<40} | {'PDR (%)':<10} | {'PSR (%)':<10} | {'Avg Delay (ms)':<15}")
        print("-" * 75)

    global_pdr = []
    global_psr = []
    global_delay = []

    for name, data in alert_data.items():
        # PDR Calculation
        pdr = min((len(data['receivers']) / data['veh_count']) * 100 if data['veh_count'] > 0 else 0, 100)

        # PSR Calculation
        psr = min((len(data['satisified_receivers']) / data['veh_count']) * 100 if data['veh_count'] > 0 else 0, 100)
        
        # Failure Rate tracking
        if len(data['receivers']) == 0:
            failed_packets += 1
        else:
            global_pdr.append(pdr)
            global_psr.append(psr)
            
        # Delay Calculation (in milliseconds)
        avg_delay = (sum(data['delays']) / len(data['delays']) * 1000) if data['delays'] else 0
        global_delay.append(avg_delay)

        if verbose:
            print(f"{name[:40]:<40} | {pdr:<10.2f} | {psr:<10.2f} | {avg_delay:<15.4f}")

    # Aggregated Metrics
    failure_rate = (failed_packets / total_packets) * 100 if total_packets > 0 else 0
    duplicate_rate = (duplicate_drops / incoming_alerts) * 100 if incoming_alerts > 0 else 0

    pdr_mean = stats.mean(global_pdr) if global_pdr else math.nan
    pdr_moe = compute_moe(global_pdr)
    psr_mean = stats.mean(global_psr) if global_psr else math.nan
    psr_moe = compute_moe(global_psr)
    delay_mean = stats.mean(global_delay) if global_delay else math.nan
    delay_moe = compute_moe(global_delay)

    if verbose:
        print("\n" + "="*30)
        print(f"SUMMARY METRICS")
        print("="*30)
        print(f"Total Unique Packets Sent: {total_packets}")
        print(f"Global Failure Rate:       {failure_rate:.2f}%")
        print(f"Global Duplicate Rate:     {duplicate_rate:.2f}%")
        print(f"PDR:                       {pdr_mean:.2f}% ± {pdr_moe:.2f}%")
        print(f"PSR:                       {psr_mean:.2f}% ± {psr_moe:.2f}%")
        print(f"Delay (Mean ± CI):         {delay_mean:.4f} ms ± {delay_moe:.4f} ms")
        print("="*30)

    values = f"{pdr_mean:.2f} ± {pdr_moe:.2f},{psr_mean:.2f} ± {psr_moe:.2f},{delay_mean:.3f} ± {delay_moe:.3f},{duplicate_rate:.2f},{failure_rate:.2f}"
    return [geocast, probability, degradation, run, values]
    
def generate_results(filename):
    with open(filename, 'w') as file:
        file.write('Geocast,Probability,Degradation,Run,PDR (%),PSR (%),Delay (ms),Duplicate Rate (%),Failure Rate (%)\n')

        report = []
        for log_filename in sorted(os.listdir('log')):
            match = LOG_NAME_RE.match(log_filename)
            if not match:
                print(f"Skipping {log_filename}: expected g-<0|1>-p-<probability>-d-<degradation>-run-<run>.log")
                continue
            report.append(analyze_ns3_logs(
                os.path.join('log', log_filename),
                match.group('geocast'),
                match.group('probability'),
                match.group('degradation'),
                match.group('run'),
            ))

        report = sorted(report, key=lambda entry: (int(entry[0]), float(entry[1]), float(entry[2]), int(entry[3])))
        for entry in report:
            file.write(','.join(entry[:4]) + ',' + entry[4] + '\n')

if __name__ == "__main__":
    generate_results('results.csv')
