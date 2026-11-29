import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNS = 3
PLACEMENTS = ['one-side', 'both-side', 'middle']
DELTAS = [0, 5, -5, 10, -10, 20, -20]
ALERT_PROBABILITY = 0.5


def trace_folder_name(now=None):
    now = time.localtime() if now is None else now
    return f"{time.strftime('%b', now)} {now.tm_mday} {time.strftime('%I:%M:%S %p', now)}"


def create_trace_folder():
    trace_root = os.path.join(ROOT, 'trace')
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
    total_runs = RUNS * len(PLACEMENTS) * len(DELTAS)
    trace_root = os.path.join(ROOT, 'trace')
    batch_dir = create_trace_folder()
    print(f"Trace folder: {os.path.relpath(batch_dir, ROOT)}", flush=True)
    print(f"Starting scene1 batch: {total_runs} simulations", flush=True)
    print(progress_bar(0, total_runs), flush=True)

    completed = 0
    case_times = {(placement, delta): []
                  for placement in PLACEMENTS for delta in DELTAS}
    batch_start = time.perf_counter()

    for run in range(1, RUNS + 1):
        run_command([os.path.join(ROOT, 'tools', 'exportTrace'), 'scene1', str(run)])
        source_trace = os.path.join(trace_root, 'scene1.tcl')
        if not os.path.isfile(source_trace):
            fail(f"exportTrace did not produce {source_trace}")

        for placement in PLACEMENTS:
            for delta in DELTAS:
                delta_label = '0' if delta == 0 else f'{delta:+d}'
                trace_fd, temporary_path = tempfile.mkstemp(
                    prefix='.scene1Trace-', suffix='.csv', dir=trace_root)
                os.close(trace_fd)
                temp_rel = os.path.relpath(temporary_path, ROOT)
                simulation = (
                    f"scene1 --placement={placement} --delta={delta_label} "
                    f"--traceFile=trace/scene1.tcl --alertTrace={temp_rel} "
                    f"--alertProbability={ALERT_PROBABILITY} --RngRun={run}"
                )
                final_path = os.path.join(
                    batch_dir,
                    f"scene1-{placement}-d{delta_label}-run-{run}.csv")
                print(f"Starting {placement}, delta={delta_label}, run={run} "
                      f"{progress_bar(completed, total_runs)}", flush=True)
                start_time = time.perf_counter()
                try:
                    progress = (f"{progress_bar(completed, total_runs)} "
                                f"{placement}, delta={delta_label}, run={run}")
                    run_command(['./waf', '--run=' + simulation], progress=progress)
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
    for placement in PLACEMENTS:
        for delta in DELTAS:
            times = case_times[(placement, delta)]
            delta_label = '0' if delta == 0 else f'{delta:+d}'
            total = sum(times)
            average = total / len(times) if times else 0.0
            print(f"{placement:<10} {delta_label:>8} {len(times):>5} "
                  f"{format_duration(total):>11} {format_duration(average):>12}")


if __name__ == '__main__':
    main()
