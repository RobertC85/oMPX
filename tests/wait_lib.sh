# wait_lib.sh: waiting helpers for the end-to-end tests, so none waits forever
# Checks:   nothing by itself: fails the calling test when the engine dies, stalls or will not exit
# Needs:    a POSIX shell, awk, pgrep; python3 for the failure messages
# Runs on:  both                           Goes on air: no
# Usage:    . tests/wait_lib.sh   (sourced from engine/)
#
# A test stops with a FAIL and the engine's log when the engine dies, stops producing audio, or won't exit.

# One engine block in seconds = Mpx::BLOCK_MS (60 ms). The other tests keep their own copy of this 0.06 (grep 0.06).
BLOCK_S=0.06

# engine_wait <status json> <audio seconds> <engine pid> <engine log>: wait until the engine has produced that much
# audio (60 ms blocks), however slow the machine. Fails the test if the engine exits or makes no progress for 5 min.
engine_wait() {
    last=-1; since=$(date +%s)
    while :; do
        # grep, not python: starting python several times a second takes a lot of CPU on an emulated machine
        b=$(grep -o '"blocks":[0-9]*' "$1" 2>/dev/null | cut -d: -f2)
        [ -n "$b" ] && awk "BEGIN { exit !($b * $BLOCK_S >= $2) }" && return 0
        if ! kill -0 "$3" 2>/dev/null; then
            echo "  [FAIL] ompxd exited before $2 s of audio (at $(python3 -c "print(round(${b:-0} * $BLOCK_S, 2))") s). Its log:"
            tail -n 25 "$4" 2>/dev/null | sed 's/^/    /'; engine_cleanup; exit 1
        fi
        if [ "${b:-0}" != "$last" ]; then last=${b:-0}; since=$(date +%s)
        elif [ $(( $(date +%s) - since )) -gt 300 ]; then
            echo "  [FAIL] ompxd stalled: no new audio for 5 min (at $(python3 -c "print(round(${b:-0} * $BLOCK_S, 2))") s). Its log:"
            tail -n 25 "$4" 2>/dev/null | sed 's/^/    /'; engine_cleanup; exit 1
        fi
        sleep 0.2
    done
}

# stop_pid <pid> <name>: SIGTERM, then up to 10 s to exit, else a FAIL line and SIGKILL. Never hangs.
stop_pid() {
    kill "$1" 2>/dev/null; i=0
    while kill -0 "$1" 2>/dev/null; do
        i=$((i + 1))
        if [ $i -gt 50 ]; then echo "  [FAIL] $2 did not exit within 10 s of SIGTERM; killed"; kill -9 "$1" 2>/dev/null; FAIL=1; break; fi
        sleep 0.2
    done
    wait "$1" 2>/dev/null
}

# leftovers <pattern>: stop processes from an earlier, interrupted run of this test (matched on their command line)
leftovers() {
    if pgrep -f "$1" >/dev/null; then
        echo "  (stopping leftovers of an earlier run: $(pgrep -f "$1" | tr '\n' ' '))"; pkill -f "$1"; sleep 1; pkill -9 -f "$1" 2>/dev/null
    fi
}

# Tests may override this to stop their helpers (test streams) when engine_wait gives up.
engine_cleanup() { :; }
