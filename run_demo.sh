#!/usr/bin/env bash
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "Usage: $0 <scenario.race> [--safe|--unsafe] [port]"
    exit 1
fi

SCENARIO="$1"
shift

MODE="--safe"
PORT="8080"

for arg in "$@"; do
    case "$arg" in
        --safe|--unsafe)
            MODE="$arg"
            ;;
        *)
            PORT="$arg"
            ;;
    esac
done

if [ ! -f "$SCENARIO" ] && [ -f "instructions/RoboRace_Companion_Files/scenarios/$SCENARIO" ]; then
    SCENARIO="instructions/RoboRace_Companion_Files/scenarios/$SCENARIO"
elif [ ! -f "$SCENARIO" ] && [ -f "instructions/scenarios/$SCENARIO" ]; then
    SCENARIO="instructions/scenarios/$SCENARIO"
fi

if [ ! -f "$SCENARIO" ]; then
    echo "Error: scenario file not found: $SCENARIO" >&2
    exit 1
fi

LAUNCHER_PID=""
cleanup() {
    if [ -n "$LAUNCHER_PID" ] && kill -0 "$LAUNCHER_PID" 2>/dev/null; then
        kill -TERM "$LAUNCHER_PID" 2>/dev/null || true
        wait "$LAUNCHER_PID" 2>/dev/null || true
    fi
}
trap cleanup INT TERM

./launcher "$SCENARIO" "$MODE" "$PORT" &
LAUNCHER_PID=$!
wait "$LAUNCHER_PID"
STATUS=$?
LAUNCHER_PID=""

if [ "$STATUS" -eq 0 ]; then
    ./verifier "$SCENARIO" events.log --phase=2
    STATUS=$?
fi

exit "$STATUS"
