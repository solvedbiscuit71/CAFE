#!/usr/bin/env bash
set -u

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT_PATH="$ROOT/scripts/run_batches.sh"
LOG_DIR="$ROOT/batch-logs"
LOCK_FILE="$LOG_DIR/scene-batches.lock"
PID_FILE="$LOG_DIR/scene-batches.pid"
LATEST_LOG="$LOG_DIR/latest.log"
PYTHON="$ROOT/.venv/bin/python"

usage() {
  echo "Usage: $0 start [--skip=scene[,scene1]] | stop | log" >&2
  exit 2
}

stop_batch() {
  local pid args pgid
  if [[ ! -r "$PID_FILE" ]] || ! read -r pid < "$PID_FILE" || [[ ! "$pid" =~ ^[1-9][0-9]*$ ]]; then
    echo "No valid batch PID found in $PID_FILE." >&2
    exit 1
  fi

  args="$(ps -p "$pid" -o args= 2>/dev/null)" || args=""
  case "$args" in
    *"$SCRIPT_PATH _run "*) ;;
    *)
      echo "No active batch process matches PID $pid." >&2
      exit 1
      ;;
  esac

  pgid="$(ps -p "$pid" -o pgid= 2>/dev/null)" || pgid=""
  pgid="${pgid//[[:space:]]/}"
  if [[ "$pgid" != "$pid" ]]; then
    echo "Refusing to stop PID $pid: it is not an isolated batch process group." >&2
    exit 1
  fi

  if ! kill -TERM -- "-$pid"; then
    echo "Failed to send TERM to batch process group $pid." >&2
    exit 1
  fi
  echo "Sent TERM to batch process group $pid."
}

run_batches() {
  local log_file="$1"
  local run_scene="$2"
  local run_scene1="$3"
  cd "$ROOT" || exit 1

  export SUMO_HOME="${SUMO_HOME:-$HOME/sumo}"
  export TRACE_EXPORTER="${TRACE_EXPORTER:-$SUMO_HOME/tools/traceExporter.py}"
  export PATH="$SUMO_HOME/bin:$PATH"

  if [[ ( "$run_scene" == 1 || "$run_scene1" == 1 ) && ! -x "$PYTHON" ]]; then
    echo "[$(date -Is)] ERROR: Python environment not found: $PYTHON"
    exit 1
  fi

  if [[ "$run_scene" == 1 ]]; then
    echo "[$(date -Is)] Starting scene.py (360 simulations)"
    "$PYTHON" -u scripts/scene.py
    local rc=$?
    if (( rc != 0 )); then
      if [[ "$run_scene1" == 1 ]]; then
        echo "[$(date -Is)] ERROR: scene.py failed with exit code $rc; scene1.py was not started."
      else
        echo "[$(date -Is)] ERROR: scene.py failed with exit code $rc."
      fi
      exit "$rc"
    fi
    echo "[$(date -Is)] scene.py finished."
  fi

  if [[ "$run_scene1" == 1 ]]; then
    echo "[$(date -Is)] Starting scene1.py (135 simulations)"
    "$PYTHON" -u scripts/scene1.py
    local rc=$?
    if (( rc != 0 )); then
      echo "[$(date -Is)] ERROR: scene1.py failed with exit code $rc."
      exit "$rc"
    fi
    echo "[$(date -Is)] scene1.py finished."
  fi

  echo "[$(date -Is)] Requested batches completed successfully."
}

case "${1:-}" in
  start)
    shift
    run_scene=1
    run_scene1=1
    while (( $# > 0 )); do
      case "$1" in
        --skip=*)
          skip_value="${1#--skip=}"
          [[ -n "$skip_value" ]] || usage
          IFS=',' read -r -a skip_items <<< "$skip_value"
          for item in "${skip_items[@]}"; do
            case "$item" in
              scene) run_scene=0 ;;
              scene1) run_scene1=0 ;;
              *) usage ;;
            esac
          done
          ;;
        *) usage ;;
      esac
      shift
    done

    if ! command -v setsid >/dev/null 2>&1; then
      echo "setsid is required to start a safely stoppable batch." >&2
      exit 1
    fi

    mkdir -p "$LOG_DIR" || exit 1
    exec 9>"$LOCK_FILE"
    if ! flock -n 9; then
      echo "A batch is already running. Check it with: $SCRIPT_PATH log" >&2
      exit 1
    fi

    if [[ "$run_scene" == 1 && "$run_scene1" == 1 ]]; then
      batch_name="scene-and-scene1"
    elif [[ "$run_scene" == 1 ]]; then
      batch_name="scene"
    elif [[ "$run_scene1" == 1 ]]; then
      batch_name="scene1"
    else
      batch_name="no-batches"
    fi
    log_file="$LOG_DIR/$batch_name-$(date +%Y%m%d-%H%M%S).log"
    ln -sfn "$(basename "$log_file")" "$LATEST_LOG"
    rm -f "$PID_FILE"
    nohup setsid bash -c 'printf "%s\n" "$$" > "$1"; shift; exec "$@"' _ "$PID_FILE" "$SCRIPT_PATH" _run "$log_file" "$run_scene" "$run_scene1" 9>&9 >>"$log_file" 2>&1 </dev/null &
    for attempt in {1..50}; do
      [[ -s "$PID_FILE" ]] && break
      sleep 0.1
    done
    if [[ ! -s "$PID_FILE" ]]; then
      echo "Failed to record the batch PID in $PID_FILE." >&2
      exit 1
    fi
    read -r batch_pid < "$PID_FILE"
    echo "Started batch process (PID $batch_pid)."
    echo "Log: $log_file"
    echo "Follow progress with: $SCRIPT_PATH log"
    ;;
  log)
    if [[ ! -e "$LATEST_LOG" ]]; then
      echo "No batch log found. Start the job first: $SCRIPT_PATH start" >&2
      exit 1
    fi
    exec tail -n 40 -F "$LATEST_LOG"
    ;;
  stop)
    stop_batch
    ;;
  _run)
    [[ $# -eq 4 ]] || usage
    run_batches "$2" "$3" "$4"
    ;;
  *)
    usage
    ;;
esac
