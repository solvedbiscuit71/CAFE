import os
import argparse
import json
import math
import subprocess
import shlex
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_CONFIG = os.path.join(ROOT, 'scripts', 'scene1.json')
PLACEMENTS = ('one-side', 'both-side', 'middle')
CONFIG_KEYS = frozenset(('alert_probability', 'runs', 'placements', 'deltas'))


def trace_folder_name(now=None):
    now = time.localtime() if now is None else now
    return f"{time.strftime('%b', now)} {now.tm_mday} {time.strftime('%I:%M:%S %p', now)}"


def create_trace_folder():
    trace_root = os.path.join(ROOT, 'trace', 'scene1')
    try:
        os.makedirs(trace_root, exist_ok=True)
    except OSError as error:
        fail(f"Cannot create trace folder {trace_root}: {error}")
    candidate = os.path.join(trace_root, trace_folder_name())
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


def format_delta(delta):
    return '0' if delta == 0 else f'{delta:+d}'


def load_config(path):
    try:
        with open(path, 'r', encoding='utf-8') as config_file:
            data = json.load(config_file)
    except FileNotFoundError:
        fail(f"Config file not found: {path}")
    except OSError as error:
        fail(f"Cannot read config file {path}: {error}")
    except json.JSONDecodeError as error:
        fail(f"Invalid JSON in {path}: {error}")

    if not isinstance(data, dict):
        fail(f"Invalid config {path}: expected an object with keys "
             f"{', '.join(sorted(CONFIG_KEYS))}")

    missing = CONFIG_KEYS - set(data)
    extra = set(data) - CONFIG_KEYS
    if missing or extra:
        parts = []
        if missing:
            parts.append(f"missing {sorted(missing)}")
        if extra:
            parts.append(f"unknown {sorted(extra)}")
        fail(f"Invalid config {path}: object has " + " and ".join(parts))

    alert_probability = data['alert_probability']
    runs = data['runs']
    placements = data['placements']
    deltas = data['deltas']

    if isinstance(alert_probability, bool) or not isinstance(alert_probability, (int, float)):
        fail(f"Invalid config {path}: alert_probability must be a number")
    if not math.isfinite(alert_probability) or not (0.0 <= alert_probability <= 1.0):
        fail(f"Invalid config {path}: alert_probability must be in [0,1]")

    if isinstance(runs, bool) or not isinstance(runs, int) or runs < 1:
        fail(f"Invalid config {path}: runs must be an integer >= 1")

    if not isinstance(placements, list) or not placements:
        fail(f"Invalid config {path}: placements must be a non-empty array")
    seen = {}
    for index, placement in enumerate(placements):
        if not isinstance(placement, str) or placement not in PLACEMENTS:
            fail(f"Invalid config {path}: placements[{index}] must be one of "
                 f"{', '.join(PLACEMENTS)}")
        if placement in seen:
            fail(f"Invalid config {path}: placements[{index}] duplicates "
                 f"placements[{seen[placement]}]")
        seen[placement] = index

    if not isinstance(deltas, list) or not deltas:
        fail(f"Invalid config {path}: deltas must be a non-empty array")
    seen = {}
    for index, delta in enumerate(deltas):
        if isinstance(delta, bool) or not isinstance(delta, int):
            fail(f"Invalid config {path}: deltas[{index}] must be an integer")
        if delta in seen:
            fail(f"Invalid config {path}: deltas[{index}] duplicates deltas[{seen[delta]}]")
        seen[delta] = index

    return {
        'alert_probability': float(alert_probability),
        'runs': runs,
        'placements': list(placements),
        'deltas': list(deltas),
    }


def run_command(command, progress=None):
    try:
        process = subprocess.Popen(command, cwd=ROOT)
        if progress is None:
            return_code = process.wait()
        else:
            interactive = sys.stdout.isatty()
            interval = 5 if interactive else 60
            started = time.monotonic()
            updated = False
            while True:
                try:
                    return_code = process.wait(timeout=interval)
                    break
                except subprocess.TimeoutExpired:
                    elapsed = format_duration(time.monotonic() - started)
                    message = f"{progress} running ({elapsed} elapsed)"
                    if interactive:
                        print(f"\r{message}", end="", flush=True)
                    else:
                        print(message, flush=True)
                    updated = True
            if updated and interactive:
                print(flush=True)
        if return_code != 0:
            raise subprocess.CalledProcessError(return_code, command)
    except subprocess.CalledProcessError as error:
        print(f"Command failed with return code {error.returncode}: {error.cmd}", file=sys.stderr)
        sys.exit(1)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--config', default=DEFAULT_CONFIG,
                        help="JSON file with alert_probability, runs, placements, "
                             "and deltas (default: scripts/scene1.json)")
    args = parser.parse_args()
    config = load_config(args.config)
    alert_probability = config['alert_probability']
    runs = config['runs']
    placements = config['placements']
    deltas = config['deltas']

    total_runs = runs * len(placements) * len(deltas)
    trace_root = os.path.join(ROOT, 'trace')
    batch_dir = create_trace_folder()
    print(f"Trace folder: {os.path.relpath(batch_dir, ROOT)}", flush=True)
    print(f"Starting scene1 batch: {total_runs} simulations", flush=True)
    print(progress_bar(0, total_runs), flush=True)

    completed = 0
    case_times = {(placement, delta): []
                  for placement in placements for delta in deltas}
    batch_start = time.perf_counter()

    for run in range(1, runs + 1):
        run_command([os.path.join(ROOT, 'tools', 'exportTrace'), 'scene1', str(run)])
        source_trace = os.path.join(trace_root, 'scene1.tcl')
        if not os.path.isfile(source_trace):
            fail(f"exportTrace did not produce {source_trace}")

        for placement in placements:
            for delta in deltas:
                delta_label = format_delta(delta)
                trace_fd, temporary_path = tempfile.mkstemp(
                    prefix='.scene1Trace-', suffix='.csv', dir=trace_root)
                os.close(trace_fd)
                temp_rel = os.path.relpath(temporary_path, ROOT)
                simulation_args = [
                    'scene1',
                    f'--placement={placement}',
                    f'--delta={delta_label}',
                    '--traceFile=trace/scene1.tcl',
                    f'--alertTrace={temp_rel}',
                    f'--alertProbability={alert_probability}',
                    f'--RngRun={run}',
                ]
                final_path = os.path.join(
                    batch_dir,
                    f"scene1-{placement}-d{delta_label}-run-{run}.csv")
                print(f"Starting {placement}, delta={delta_label}, run={run} "
                      f"{progress_bar(completed, total_runs)}", flush=True)
                start_time = time.perf_counter()
                try:
                    progress = (f"{progress_bar(completed, total_runs)} "
                                f"{placement}, delta={delta_label}, run={run}")
                    run_command(['./waf', '--run=' + shlex.join(simulation_args)], progress=progress)
                    if not os.path.isfile(temporary_path) or os.path.getsize(temporary_path) == 0:
                        fail(f"Simulation produced no nonempty alert trace for {final_path}")
                    os.replace(temporary_path, final_path)
                finally:
                    if os.path.exists(temporary_path):
                        os.remove(temporary_path)
                case_times[(placement, delta)].append(time.perf_counter() - start_time)
                completed += 1
                print(f"Completed {placement}, delta={delta_label}, run={run} "
                      f"{progress_bar(completed, total_runs)}", flush=True)

        os.replace(source_trace, os.path.join(batch_dir, f'mobility-run-{run}.tcl'))

    elapsed = time.perf_counter() - batch_start
    print(f"Batch took: {format_duration(elapsed)}")
    print("Placement  Delta (m)  Runs  Total time  Average/run")
    for placement in placements:
        for delta in deltas:
            times = case_times[(placement, delta)]
            delta_label = format_delta(delta)
            total = sum(times)
            average = total / len(times) if times else 0.0
            print(f"{placement:<10} {delta_label:>8} {len(times):>5} "
                  f"{format_duration(total):>11} {format_duration(average):>12}")


if __name__ == '__main__':
    main()
