import os
import argparse
import json
import re
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
START_TIME = 60
STOP_TIME = 120
RNG_RUN_BASE = 47
DEFAULT_CONFIG = os.path.join(ROOT, 'scripts', 'scene.json')
CASE_KEYS = frozenset(('probability', 'availability', 'geocast', 'runs'))
EXPECTED_FLOWS = 24

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from get_pvalue import p


def fmt(value):
    return ('%.10f' % value).rstrip('0').rstrip('.') or '0'


def case_key(case):
    return (fmt(case['probability']), fmt(case['availability']), case['geocast'])


def trace_folder_name(now=None):
    now = time.localtime() if now is None else now
    return f"{time.strftime('%b', now)} {now.tm_mday} {time.strftime('%I:%M:%S %p', now)}"


def create_trace_folder():
    trace_root = os.path.join(ROOT, 'trace')
    try:
        os.makedirs(trace_root, exist_ok=True)
    except OSError as error:
        fail(f"Cannot create trace folder {trace_root}: {error}")
    base = trace_folder_name()
    candidate = os.path.join(trace_root, base)
    try:
        os.makedirs(candidate)
    except OSError as error:
        fail(f"Cannot create trace folder {candidate}: {error}")
    return candidate


def progress_bar(done, total, width=30):
    filled = width * done // total
    if filled >= width:
        bar = '=' * width
    else:
        bar = '=' * filled + '>' + ' ' * (width - filled - 1)
    return f"({done}/{total}) [{bar}] {done * 100 // total}%"


def format_duration(seconds):
    total = int(round(seconds))
    hours, remainder = divmod(total, 3600)
    minutes, secs = divmod(remainder, 60)
    parts = []
    if hours:
        parts.append(f"{hours}hr")
    if hours or minutes:
        parts.append(f"{minutes}m")
    parts.append(f"{secs}s")
    return ' '.join(parts)


def fail(message):
    print(message, file=sys.stderr)
    sys.exit(1)


def load_config(path):
    try:
        with open(path, 'r') as config_file:
            data = json.load(config_file)
    except FileNotFoundError:
        fail(f"Config file not found: {path}")
    except OSError as error:
        fail(f"Cannot read config file {path}: {error}")
    except json.JSONDecodeError as error:
        fail(f"Invalid JSON in {path}: {error}")

    if not isinstance(data, dict) or not isinstance(data.get('cases'), list):
        fail(f"Invalid config {path}: expected an object with a 'cases' array")
    if not data['cases']:
        fail(f"Invalid config {path}: 'cases' must not be empty")

    cases = []
    seen = {}
    for index, raw in enumerate(data['cases']):
        label = f"cases[{index}]"
        if not isinstance(raw, dict):
            fail(f"Invalid config {path}: {label} must be an object")

        missing = CASE_KEYS - set(raw)
        extra = set(raw) - CASE_KEYS
        if missing or extra:
            parts = []
            if missing:
                parts.append(f"missing {sorted(missing)}")
            if extra:
                parts.append(f"unknown {sorted(extra)}")
            fail(f"Invalid config {path}: {label} has " + " and ".join(parts))

        probability = raw['probability']
        availability = raw['availability']
        geocast = raw['geocast']
        runs = raw['runs']

        if isinstance(probability, bool) or not isinstance(probability, (int, float)):
            fail(f"Invalid config {path}: {label}.probability must be a number")
        if not (0.0 < probability <= 1.0):
            fail(f"Invalid config {path}: {label}.probability must be in (0,1]")

        if isinstance(availability, bool) or not isinstance(availability, (int, float)):
            fail(f"Invalid config {path}: {label}.availability must be a number")
        if not (0.0 <= availability <= 1.0):
            fail(f"Invalid config {path}: {label}.availability must be in [0,1]")

        if isinstance(geocast, bool) or not isinstance(geocast, int) or geocast not in (0, 1):
            fail(f"Invalid config {path}: {label}.geocast must be 0 or 1")

        if isinstance(runs, bool) or not isinstance(runs, int) or runs < 1:
            fail(f"Invalid config {path}: {label}.runs must be an integer >= 1")

        key = (fmt(probability), fmt(availability), geocast)
        if key in seen:
            fail(f"Invalid config {path}: {label} duplicates cases[{seen[key]}] "
                 f"(same probability, availability, and geocast -> same log filename)")
        seen[key] = index

        cases.append({
            'probability': float(probability),
            'availability': float(availability),
            'geocast': geocast,
            'runs': runs,
        })

    return cases


def write_route_file(total_probability):
    route_probability = p(total_probability)
    route_path = os.path.join(ROOT, 'sumo', 'scene', 'scene.rou.xml')
    with open(route_path, 'r') as route_file:
        content = route_file.read()

    updated, count = re.subn(
        r'probability="[^"]*"',
        f'probability="{route_probability:.12f}"',
        content,
    )
    if count != EXPECTED_FLOWS:
        print(f"Invalid route template: expected {EXPECTED_FLOWS} flows, found {count}", file=sys.stderr)
        sys.exit(1)

    temporary_path = route_path + '.tmp'
    with open(temporary_path, 'w') as route_file:
        route_file.write(updated)
    os.replace(temporary_path, route_path)
    print(f"{total_probability} -> {route_probability}")
    return route_probability


def run_command(command):
    try:
        subprocess.run(command, cwd=ROOT, check=True)
    except subprocess.CalledProcessError as error:
        print(f"Command failed with return code {error.returncode}: {error.cmd}", file=sys.stderr)
        sys.exit(1)


def build_plan(cases):
    """Return [(probability, [(run, [case, ...]), ...]), ...].

    One entry per probability in first-appearance order; one (run, active_cases)
    entry per run 1..max(runs) for that probability. Each case appears in every
    run up to its own `runs`.
    """
    grouped = {}
    for case in cases:
        grouped.setdefault(case['probability'], []).append(case)

    plan = []
    for probability, group in grouped.items():
        max_runs = max(case['runs'] for case in group)
        runs = []
        for run in range(1, max_runs + 1):
            runs.append((run, [case for case in group if case['runs'] >= run]))
        plan.append((probability, runs))
    return plan


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--config', default=DEFAULT_CONFIG,
                        help="JSON file with a 'cases' array of "
                             "{probability, availability, geocast, runs} objects "
                             "(default: scripts/scene.json)")
    args = parser.parse_args()
    cases = load_config(args.config)

    trace_dir = create_trace_folder()
    print(f"Trace folder: {os.path.relpath(trace_dir, ROOT)}")

    case_times = {case_key(case): 0.0 for case in cases}
    batch_start = time.perf_counter()
    total_runs = sum(
        len(active_cases)
        for _, runs in build_plan(cases)
        for _, active_cases in runs
    )
    completed_runs = 0

    route_path = os.path.join(ROOT, 'sumo', 'scene', 'scene.rou.xml')
    with open(route_path, 'r') as route_file:
        original_routes = route_file.read()

    try:
        for probability, runs in build_plan(cases):
            write_route_file(probability)
            for run, active_cases in runs:
                run_command([os.path.join(ROOT, 'tools', 'exportTrace'), 'scene', str(run)])
                source_tcl = os.path.join(ROOT, 'trace', 'scene.tcl')
                if not os.path.isfile(source_tcl):
                    fail(f"exportTrace did not produce {source_tcl}")
                for case in active_cases:
                    completed_runs += 1
                    print(progress_bar(completed_runs, total_runs), flush=True)
                    rng_run = RNG_RUN_BASE + run - 1
                    forwarding = 'geocast' if case['geocast'] else 'broadcast'
                    trace_name = (
                        f"g-{case['geocast']}-p-{fmt(probability)}-a-{fmt(case['availability'])}-run-{run}.csv"
                    )
                    trace_fd, temporary_trace_path = tempfile.mkstemp(
                        prefix='.alertTrace-', suffix='.csv',
                        dir=os.path.join(ROOT, 'trace'),
                    )
                    os.close(trace_fd)
                    trace_path = os.path.relpath(temporary_trace_path, ROOT)
                    final_trace_path = os.path.join(trace_dir, trace_name)
                    simulation = (
                        f"scene --RngRun={rng_run} --startTime={START_TIME} "
                        f"--stopTime={STOP_TIME} --availability={fmt(case['availability'])} "
                        f"--forwarding={forwarding} --enableHello "
                        f"--batchProgressCurrent={completed_runs} "
                        f"--batchProgressTotal={total_runs} --alertTrace={trace_path}"
                    )
                    print('-' * 50)
                    print("Execute:", simulation)
                    print('-' * 50)
                    start_time = time.perf_counter()
                    try:
                        run_command(['./waf', '--run=' + simulation])
                        elapsed_time = time.perf_counter() - start_time
                        os.replace(temporary_trace_path, final_trace_path)
                    finally:
                        if os.path.exists(temporary_trace_path):
                            os.remove(temporary_trace_path)
                    case_times[case_key(case)] += elapsed_time
                    print(f"Took: {elapsed_time:.4f} seconds")
    finally:
        temporary_path = route_path + '.tmp'
        with open(temporary_path, 'w') as route_file:
            route_file.write(original_routes)
        os.replace(temporary_path, route_path)

    total_elapsed = time.perf_counter() - batch_start
    print()
    print(f"Total time: {format_duration(total_elapsed)}")
    print("Time per configuration:")
    headers = ('Probability', 'Availability', 'Forwarding', 'Runs', 'Elapsed')
    rows = []
    for case in cases:
        forwarding = 'geocast' if case['geocast'] else 'broadcast'
        rows.append((
            fmt(case['probability']),
            fmt(case['availability']),
            forwarding,
            str(case['runs']),
            format_duration(case_times[case_key(case)]),
        ))
    widths = [max(len(header), *(len(row[index]) for row in rows))
              for index, header in enumerate(headers)]
    print(" | ".join(header.ljust(widths[index])
                     for index, header in enumerate(headers)))
    print("-+-".join('-' * width for width in widths))
    for row in rows:
        print(" | ".join(value.ljust(widths[index])
                         for index, value in enumerate(row)))


if __name__ == '__main__':
    main()
