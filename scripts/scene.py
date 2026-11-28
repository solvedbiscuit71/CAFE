import os
import argparse
import json
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
START_TIME = 60
STOP_TIME = 120
RNG_RUN_BASE = 47
DEFAULT_CONFIG = os.path.join(ROOT, 'scripts', 'scene.json')
CASE_KEYS = frozenset(('probability', 'degradation', 'geocast', 'runs'))
EXPECTED_FLOWS = 24

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from get_pvalue import p


def fmt(value):
    return ('%.10f' % value).rstrip('0').rstrip('.') or '0'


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
        degradation = raw['degradation']
        geocast = raw['geocast']
        runs = raw['runs']

        if isinstance(probability, bool) or not isinstance(probability, (int, float)):
            fail(f"Invalid config {path}: {label}.probability must be a number")
        if not (0.0 < probability <= 1.0):
            fail(f"Invalid config {path}: {label}.probability must be in (0,1]")

        if isinstance(degradation, bool) or not isinstance(degradation, (int, float)):
            fail(f"Invalid config {path}: {label}.degradation must be a number")
        if not (0.0 <= degradation <= 1.0):
            fail(f"Invalid config {path}: {label}.degradation must be in [0,1]")

        if isinstance(geocast, bool) or not isinstance(geocast, int) or geocast not in (0, 1):
            fail(f"Invalid config {path}: {label}.geocast must be 0 or 1")

        if isinstance(runs, bool) or not isinstance(runs, int) or runs < 1:
            fail(f"Invalid config {path}: {label}.runs must be an integer >= 1")

        key = (fmt(probability), fmt(degradation), geocast)
        if key in seen:
            fail(f"Invalid config {path}: {label} duplicates cases[{seen[key]}] "
                 f"(same probability, degradation, and geocast -> same log filename)")
        seen[key] = index

        cases.append({
            'probability': float(probability),
            'degradation': float(degradation),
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
                             "{probability, degradation, geocast, runs} objects "
                             "(default: scripts/scene.json)")
    args = parser.parse_args()
    cases = load_config(args.config)

    os.makedirs(os.path.join(ROOT, 'trace'), exist_ok=True)
    os.makedirs(os.path.join(ROOT, 'log'), exist_ok=True)

    route_path = os.path.join(ROOT, 'sumo', 'scene', 'scene.rou.xml')
    with open(route_path, 'r') as route_file:
        original_routes = route_file.read()

    try:
        for probability, runs in build_plan(cases):
            write_route_file(probability)
            for run, active_cases in runs:
                run_command([os.path.join(ROOT, 'tools', 'exportTrace'), 'scene', str(run)])
                for case in active_cases:
                    rng_run = RNG_RUN_BASE + run - 1
                    forwarding = 'geocast' if case['geocast'] else 'broadcast'
                    simulation = (
                        f"scene --RngRun={rng_run} --startTime={START_TIME} "
                        f"--stopTime={STOP_TIME} --degradation={fmt(case['degradation'])} "
                        f"--forwarding={forwarding} --enableHello"
                    )
                    log_path = os.path.join(
                        ROOT, 'log',
                        f"g-{case['geocast']}-p-{fmt(probability)}-d-{fmt(case['degradation'])}-run-{run}.log",
                    )
                    print('-' * 50)
                    print("Execute:", simulation)
                    print('-' * 50)
                    start_time = time.perf_counter()
                    run_command([os.path.join(ROOT, 'tools', 'sim'), simulation, log_path])
                    elapsed_time = time.perf_counter() - start_time
                    print(f"Took: {elapsed_time:.4f} seconds")
    finally:
        temporary_path = route_path + '.tmp'
        with open(temporary_path, 'w') as route_file:
            route_file.write(original_routes)
        os.replace(temporary_path, route_path)


if __name__ == '__main__':
    main()
