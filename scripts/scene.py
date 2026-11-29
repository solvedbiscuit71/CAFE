import os
import argparse
import hashlib
import json
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
START_TIME = 60
STOP_TIME = 120
RNG_SEED = 1
RNG_RUN_BASE = 46
DEFAULT_CONFIG = os.path.join(ROOT, 'scripts', 'scene.json')
CASE_KEYS = frozenset(('probability', 'availability', 'mode', 'runs'))
MODES = ('geocast', 'broadcast', 'push-vndn', 'dcn-roundabout')
COMPARISON_MODES = frozenset(('push-vndn', 'dcn-roundabout'))
EXPECTED_FLOWS = 24

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from get_pvalue import p


def fmt(value):
    return ('%.10f' % value).rstrip('0').rstrip('.') or '0'


def case_key(case):
    return (fmt(case['probability']), fmt(case['availability']), case['mode'])


def is_comparison_batch(cases):
    return any(case['mode'] in COMPARISON_MODES for case in cases)


def trace_folder_name(now=None):
    now = time.localtime() if now is None else now
    return f"{time.strftime('%b', now)} {now.tm_mday} {time.strftime('%I:%M:%S %p', now)}"


def create_trace_folder():
    trace_root = os.path.join(ROOT, 'trace', 'scene')
    try:
        os.makedirs(trace_root, exist_ok=True)
    except OSError as error:
        fail(f"Cannot create trace folder {trace_root}: {error}")
    base = trace_folder_name()
    candidate = os.path.join(trace_root, base)
    suffix = 1
    while True:
        try:
            os.makedirs(candidate)
            return candidate
        except FileExistsError:
            candidate = os.path.join(trace_root, f"{base}-{suffix}")
            suffix += 1
        except OSError as error:
            fail(f"Cannot create trace folder {candidate}: {error}")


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


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def run_checked(command, *, capture=False):
    try:
        return subprocess.run(
            command, cwd=ROOT, check=True, text=True,
            stdout=subprocess.PIPE if capture else None,
            stderr=subprocess.PIPE if capture else None,
        )
    except subprocess.CalledProcessError as error:
        detail = error.stderr.strip() if capture and error.stderr else ''
        fail(f"Command failed ({error.returncode}): {shlex.join(command)}"
             + (f"\n{detail}" if detail else ''))
    except OSError as error:
        fail(f"Cannot run {shlex.join(command)}: {error}")


def write_manifest(batch_dir, manifest):
    path = os.path.join(batch_dir, 'benchmark.json')
    fd, temporary = tempfile.mkstemp(prefix='.benchmark-', suffix='.json', dir=batch_dir)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as output:
            json.dump(manifest, output, indent=2, sort_keys=True)
            output.write('\n')
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.remove(temporary)


def trace_active_ids(path):
    active = []
    with open(path, 'r', encoding='utf-8', newline='') as source:
        for line_number, row in enumerate(source, 1):
            fields = row.rstrip('\r\n').split(',')
            if len(fields) != 5 or fields[0] != 'rsu_active':
                continue
            if fields[3] != '-' or fields[4] != '0':
                fail(f"Invalid rsu_active row at {path}:{line_number}")
            try:
                node_id = int(fields[2])
            except ValueError:
                fail(f"Invalid RSU node ID at {path}:{line_number}")
            if node_id < 0 or node_id in active:
                fail(f"Duplicate or invalid RSU node ID at {path}:{line_number}")
            active.append(node_id)
    return sorted(active)


def source_metadata():
    revision = run_checked(['git', 'rev-parse', 'HEAD'], capture=True).stdout.strip()
    dirty = bool(run_checked(['git', 'status', '--porcelain'], capture=True).stdout.strip())
    sumo_version = run_checked(['sumo', '--version'], capture=True).stdout.splitlines()
    if not sumo_version:
        fail("sumo --version returned no output")
    executable = os.path.join(ROOT, 'build', 'scratch', 'scene-compare')
    inputs = {
        'scene_binary': executable,
        'sumo_config': os.path.join(ROOT, 'sumo', 'scene', 'scene.sumocfg'),
        'sumo_network': os.path.join(ROOT, 'sumo', 'scene', 'scene.net.xml'),
    }
    hashes = {}
    for name, path in inputs.items():
        if not os.path.isfile(path):
            fail(f"Required benchmark input is missing: {path}")
        hashes[name] = {'path': os.path.relpath(path, ROOT), 'sha256': sha256(path)}
    return revision, dirty, sumo_version[0], hashes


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
        mode = raw['mode']
        runs = raw['runs']

        if isinstance(probability, bool) or not isinstance(probability, (int, float)):
            fail(f"Invalid config {path}: {label}.probability must be a number")
        if not (0.0 < probability <= 1.0):
            fail(f"Invalid config {path}: {label}.probability must be in (0,1]")

        if isinstance(availability, bool) or not isinstance(availability, (int, float)):
            fail(f"Invalid config {path}: {label}.availability must be a number")
        if not (0.0 <= availability <= 1.0):
            fail(f"Invalid config {path}: {label}.availability must be in [0,1]")

        if not isinstance(mode, str) or mode not in MODES:
            fail(f"Invalid config {path}: {label}.mode must be one of {', '.join(MODES)}")
        if mode == 'dcn-roundabout' and availability != 0.0:
            fail(f"Invalid config {path}: {label}.dcn-roundabout requires availability 0")

        if isinstance(runs, bool) or not isinstance(runs, int) or runs < 1:
            fail(f"Invalid config {path}: {label}.runs must be an integer >= 1")

        key = (fmt(probability), fmt(availability), mode)
        if key in seen:
            fail(f"Invalid config {path}: {label} duplicates cases[{seen[key]}] "
                 f"(same probability, availability, and mode -> same trace filename)")
        seen[key] = index

        cases.append({
            'probability': float(probability),
            'availability': float(availability),
            'mode': mode,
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
                             "{probability, availability, mode, runs} objects "
                             "(default: scripts/scene.json)")
    args = parser.parse_args()
    cases = load_config(args.config)
    comparison = is_comparison_batch(cases)

    manifest = None
    if comparison:
        run_checked(['./waf', 'build', '--targets=scene-compare'])
        revision, dirty, sumo_version, input_hashes = source_metadata()
        manifest = {
            'schema_version': 1,
            'cases': [
                {'probability': case['probability'],
                 'availability': case['availability'],
                 'forwarding': case['mode'], 'runs': case['runs']}
                for case in cases
            ],
            'availability_semantics': 'nominal requested RSU activation probability',
            'requested_seed': RNG_SEED,
            'run_seed_base': RNG_RUN_BASE,
            'start_time': START_TIME,
            'stop_time': STOP_TIME,
            'threshold': 0.5,
            'sumo_version': sumo_version,
            'source_revision': revision,
            'source_dirty': dirty,
            'input_hashes': input_hashes,
            'artifacts': [],
            'trace_files': [],
        }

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
    masks = {}

    route_path = os.path.join(ROOT, 'sumo', 'scene', 'scene.rou.xml')
    with open(route_path, 'r') as route_file:
        original_routes = route_file.read()

    access_dir = tempfile.mkdtemp(
        prefix='.scene-batch-', dir=os.path.join(ROOT, 'trace', 'scene'))
    access_path = os.path.join(access_dir, 'out')
    try:
        os.symlink(trace_dir, access_path)
    except OSError as error:
        os.rmdir(access_dir)
        fail(f"Cannot create temporary trace access path {access_path}: {error}")
    access_rel = os.path.relpath(access_path, ROOT)

    try:
        for probability, runs in build_plan(cases):
            write_route_file(probability)
            if comparison:
                route_name = f"routes-p-{fmt(probability)}.rou.xml"
                route_archive = os.path.join(trace_dir, route_name)
                shutil.copyfile(route_path, route_archive)
                manifest['artifacts'].append({
                    'kind': 'route', 'path': route_name,
                    'probability': probability, 'sha256': sha256(route_archive),
                })
            for run, active_cases in runs:
                source_tcl = os.path.join(ROOT, 'trace', 'scene.tcl')
                if os.path.exists(source_tcl):
                    os.remove(source_tcl)
                run_checked([os.path.join(ROOT, 'tools', 'exportTrace'), 'scene', str(run)])
                if not os.path.isfile(source_tcl):
                    fail(f"exportTrace did not produce {source_tcl}")
                if comparison and os.path.getsize(source_tcl) == 0:
                    fail(f"exportTrace did not produce a nonempty {source_tcl}")
                mobility_rel = None
                if comparison:
                    mobility_name = f"mobility-p-{fmt(probability)}-run-{run}.tcl"
                    mobility_path = os.path.join(trace_dir, mobility_name)
                    shutil.copyfile(source_tcl, mobility_path)
                    manifest['artifacts'].append({
                        'kind': 'mobility', 'path': mobility_name,
                        'probability': probability, 'run': run,
                        'sha256': sha256(mobility_path),
                    })
                    mobility_rel = os.path.join(access_rel, mobility_name)
                for case in active_cases:
                    completed_runs += 1
                    print(progress_bar(completed_runs, total_runs), flush=True)
                    rng_run = RNG_RUN_BASE + run
                    availability = case['availability']
                    forwarding = case['mode']
                    if comparison:
                        trace_name = (
                            f"b-{forwarding}-p-{fmt(probability)}-a-{fmt(availability)}-run-{run}.csv"
                        )
                    else:
                        flag = 1 if forwarding == 'geocast' else 0
                        trace_name = (
                            f"g-{flag}-p-{fmt(probability)}-a-{fmt(availability)}-run-{run}.csv"
                        )
                    trace_fd, temporary_trace_path = tempfile.mkstemp(
                        prefix='.alertTrace-', suffix='.csv', dir=trace_dir,
                    )
                    os.close(trace_fd)
                    final_trace_path = os.path.join(trace_dir, trace_name)
                    trace_rel = os.path.join(access_rel, os.path.basename(temporary_trace_path))
                    if comparison:
                        simulation_args = [
                            'scene-compare', f'--RngSeed={RNG_SEED}', f'--RngRun={rng_run}',
                            f'--startTime={START_TIME}', f'--stopTime={STOP_TIME}',
                            f'--availability={fmt(availability)}',
                            f'--forwarding={forwarding}', '--benchmark',
                            f'--mobilityTrace={mobility_rel}',
                            f'--alertTrace={trace_rel}',
                            f'--batchProgressCurrent={completed_runs}',
                            f'--batchProgressTotal={total_runs}',
                        ]
                        if forwarding in ('geocast', 'broadcast') and availability > 0:
                            simulation_args.append('--enableHello')
                        command = ['./waf', '--run-no-build=' + shlex.join(simulation_args)]
                    else:
                        simulation_args = [
                            'scene', f'--RngRun={rng_run}',
                            f'--startTime={START_TIME}', f'--stopTime={STOP_TIME}',
                            f'--availability={fmt(availability)}',
                            f'--forwarding={forwarding}', '--enableHello',
                            f'--batchProgressCurrent={completed_runs}',
                            f'--batchProgressTotal={total_runs}',
                            f'--alertTrace={trace_rel}',
                        ]
                        command = ['./waf', '--run=' + shlex.join(simulation_args)]
                    print('-' * 50)
                    print("Execute:", shlex.join(command))
                    print('-' * 50)
                    start_time = time.perf_counter()
                    try:
                        run_checked(command)
                        active_ids = None
                        if comparison:
                            if not os.path.isfile(temporary_trace_path) or os.path.getsize(temporary_trace_path) == 0:
                                fail(f"Simulation produced no nonempty alert trace for {trace_name}")
                            active_ids = trace_active_ids(temporary_trace_path)
                            mask_key = (fmt(probability), run, fmt(availability))
                            previous_ids = masks.setdefault(mask_key, active_ids)
                            if previous_ids != active_ids:
                                fail(f"Inconsistent active RSU mask for probability {probability}, "
                                     f"availability {availability}, run {run}")
                        elapsed_time = time.perf_counter() - start_time
                        os.replace(temporary_trace_path, final_trace_path)
                    finally:
                        if os.path.exists(temporary_trace_path):
                            os.remove(temporary_trace_path)
                    case_times[case_key(case)] += elapsed_time
                    if comparison:
                        manifest['trace_files'].append({
                            'probability': probability, 'availability': availability,
                            'forwarding': forwarding, 'run': run,
                            'rng_seed': RNG_SEED, 'rng_run': rng_run,
                            'path': trace_name, 'sha256': sha256(final_trace_path),
                            'active_rsus': active_ids,
                        })
                    print(f"Took: {elapsed_time:.4f} seconds")
        if comparison:
            write_manifest(trace_dir, manifest)
    finally:
        try:
            temporary_path = route_path + '.tmp'
            with open(temporary_path, 'w') as route_file:
                route_file.write(original_routes)
            os.replace(temporary_path, route_path)
        finally:
            shutil.rmtree(access_dir)

    total_elapsed = time.perf_counter() - batch_start
    print()
    print(f"Total time: {format_duration(total_elapsed)}")
    print("Time per configuration:")
    headers = ('Probability', 'Availability', 'Mode', 'Runs', 'Elapsed')
    rows = []
    for case in cases:
        rows.append((
            fmt(case['probability']),
            fmt(case['availability']),
            case['mode'],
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
