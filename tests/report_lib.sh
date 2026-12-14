# report_lib.sh: the shared framework of the phaseN_report.sh scripts
# Checks:   nothing by itself: runs each step under a time limit and writes one redacted report file
# Needs:    GNU timeout, a built obj/ompxd
# Runs on:  both                           Goes on air: no
# Usage:    . "$(dirname "$0")/report_lib.sh"   (sourced by a report script, see below)
#
# Everything goes into one text report, so nothing
# has to be copied off the screen. The screen shows one line per step with a running clock.
#
#   . "$(dirname "$0")/report_lib.sh"
#   report_begin <phase>
#   report_step <id> <title> <about> <shell function> <time limit, s> [regex of noise lines to leave out]
#   report_end
#
# Each step runs as its own process group under a time limit (GNU timeout); when the limit passes, the step and
# everything it started (engines, test streams) are stopped, the report notes it with the step's recent logs, and
# the next step runs. Ctrl-C stops the run and still writes the report. While running, each step's output is kept in
# ~/ompx-reports/<report name>.parts/, so even a killed run leaves something to send.
#
# The report goes to $REPORT_DIR (default ~/ompx-reports). Passwords (key=value, "key": value) and user:password@
# in URLs are replaced with REDACTED. Set STEPS="id id ..." to run only some steps, LIMIT_X=10 to allow ten times the time limits (a slow VM).

REPORT_DIR=${REPORT_DIR:-$HOME/ompx-reports}
ENGINE=$(cd "$(dirname "$0")/.." && pwd)
R_SCRIPT=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")

report_redact() {
    sed -e 's/\("\(\w*_\)\?pass\(word\|wd\)\?"[ ]*:[ ]*"\)[^"]*/\1REDACTED/gI' \
        -e 's/\(\b\(\w*_\)\?pass\(word\|wd\)\?[ ]*[=:][ ]*\).*/\1REDACTED/I' \
        -e 's#\(://[^/:@ ]*:\)[^@/ ]*@#\1REDACTED@#g'
}

report_begin() {   # report_begin <phase>
    R_PHASE=$1; R_N=0; R_FAILS=0; R_DONE=0; R_PID=; R_CUR=
    mkdir -p "$REPORT_DIR" || exit 1
    REPORT=$REPORT_DIR/ompx-phase$1-$(date +%Y%m%d-%H%M%S).txt
    R_TMP=$REPORT.parts; mkdir -p "$R_TMP" || exit 1
    : > "$R_TMP/summary"; : > "$R_TMP/body"
    {
        echo "oMPX phase $1 report"
        echo "date      : $(date '+%Y-%m-%d %H:%M:%S %Z (UTC%z)')"
        echo "ompxd     : $("$ENGINE/obj/ompxd" --version 2>&1 | head -n 1)"
        echo "folder    : $ENGINE"
        # the newest package of this phase (ompx-phase5.tgz, ompx-phase5b.tgz, ...)
        pkg=$(ls -t "$HOME"/ompx-phase"$1"*.tgz 2>/dev/null | head -n 1); [ -n "$pkg" ] || pkg=$HOME/ompx-phase$1.tgz
        if [ -f "$pkg" ]; then echo "package   : $(md5sum < "$pkg" | cut -d' ' -f1)  $(stat -c %s "$pkg") bytes  ($pkg)"
        else echo "package   : $pkg not found"; fi
        echo "system    : $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-unknown}"), kernel $(uname -srm)"
        echo "cpu       : $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//'), $(nproc) cores"
        echo "memory    : $(free -m | awk '/^Mem:/ {print $2 " MB total, " $7 " MB available"}')"
        echo "load      : $(cut -d' ' -f1-3 /proc/loadavg) (before the checks)"
        echo "steps     : ${STEPS:-all}"
        echo "ompxd/test processes already running before the checks:"
        report_procs
    } > "$R_TMP/head"
    trap report_abort INT TERM HUP
    echo "oMPX phase $1 checks. Everything goes into one report file; this screen shows only the results."
    echo "Ctrl-C stops the checks and still writes the report."
}

report_procs() {   # engines and test helpers still running, if any
    p=$(ps -eo pid,etime,args | grep -E '[o]mpxd|[t]one_stream|[r]ds_decode|[s]ca_check|[s]pectrum\.py' | grep -v "$R_SCRIPT")
    if [ -n "$p" ]; then echo "$p" | sed 's/^/  /'; else echo "  none"; fi
}

report_logs() {   # report_logs <stamp file>: logs written since the step started, last 40 lines each
    find /tmp -maxdepth 2 -newer "$1" -type f \( -name '*.log' -o -name '*.events' -o -name '*events.log' \) 2>/dev/null |
    while read -r f; do echo "--- $f (last 40 lines)"; tail -n 40 "$f"; done
}

report_record() {   # report_record <n> <id> <title> <rc> <verdict> <took> <start> <noise regex>
    raw=$R_TMP/step$1; dropped=0
    if [ -n "$8" ]; then dropped=$(grep -Ec "$8" "$raw"); grep -Ev "$8" "$raw" > "$raw.kept"; mv "$raw.kept" "$raw"; fi
    printf '  %-2s %-34s %-9s %s\n' "$1." "$3" "$5" "$6" >> "$R_TMP/summary"
    {
        echo; echo "================================================================================"
        echo "$1. $3  [$2]"
        echo "started $7, took $6, exit code $4, result $5"
        [ "$dropped" -gt 0 ] && echo "($dropped noise lines matching '$8' left out)"
        echo "--------------------------------------------------------------------------------"
        cat "$raw"
        if [ "$5" != PASS ] && [ "$5" != done ]; then
            echo; echo "---- diagnostics: processes still running"; report_procs
            echo "---- diagnostics: logs written during this step"; report_logs "$R_TMP/stamp$1"
        fi
    } >> "$R_TMP/body"
    R_DONE=$((R_DONE + 1))
}

report_step() {   # report_step <id> <title> <about> <function> <limit s> [noise regex]
    if [ -n "$STEPS" ]; then case " $STEPS " in *" $1 "*) ;; *) return 0 ;; esac; fi
    R_N=$((R_N + 1)); raw=$R_TMP/step$R_N; touch "$R_TMP/stamp$R_N"
    t0=$(date +%s); start=$(date '+%H:%M:%S')
    R_CUR="$R_N|$1|$2|$t0|$start|$6"
    timeout -k 15 $(( $5 * ${LIMIT_X:-1} )) sh "$R_SCRIPT" --step "$4" > "$raw" 2>&1 < /dev/null & R_PID=$!
    while kill -0 $R_PID 2>/dev/null; do
        dt=$(( $(date +%s) - t0 )); printf '\r%d. %s (%s) ... %dm%02ds ' "$R_N" "$2" "$3" $((dt / 60)) $((dt % 60))
        sleep 2
    done
    wait $R_PID; rc=$?; R_PID=; R_CUR=
    dt=$(( $(date +%s) - t0 )); took="$((dt / 60))m$(printf %02d $((dt % 60)))s"
    if [ $rc -eq 124 ] || [ $rc -eq 137 ]; then verdict=TIMED-OUT; R_FAILS=$((R_FAILS + 1))
        echo "== stopped: no result after the $(( $5 * ${LIMIT_X:-1} )) s limit ==" >> "$raw"
    elif [ $rc -ne 0 ] || grep -Eq '\[FAIL\]|: FAIL$' "$raw"; then verdict=FAIL; R_FAILS=$((R_FAILS + 1))
    elif grep -Eq ': PASS$' "$raw"; then verdict=PASS
    else verdict=done; fi
    printf '\r%d. %s (%s) ... %s (%s)        \n' "$R_N" "$2" "$3" "$verdict" "$took"
    report_record $R_N "$1" "$2" $rc $verdict "$took" "$start" "$6"
}

report_abort() {   # Ctrl-C, kill or a dropped SSH connection: stop the running step, keep what it printed
    trap - INT TERM HUP
    echo; echo "stopping: writing the report so far"
    if [ -n "$R_PID" ]; then
        kill -TERM $R_PID 2>/dev/null; i=0
        while kill -0 $R_PID 2>/dev/null && [ $i -lt 20 ]; do sleep 1; i=$((i + 1)); done
        IFS='|' read -r n id title t0 start noise <<EOF
$R_CUR
EOF
        dt=$(( $(date +%s) - t0 ))
        echo "== stopped by the user (or the connection dropped) after $dt s ==" >> "$R_TMP/step$n"
        R_FAILS=$((R_FAILS + 1))
        report_record "$n" "$id" "$title" 130 STOPPED "$((dt / 60))m$(printf %02d $((dt % 60)))s" "$start" "$noise"
    fi
    report_end stopped; exit 130
}

report_end() {   # report_end [stopped]
    trap - INT TERM HUP
    {
        cat "$R_TMP/head"
        [ -n "$1" ] && echo "NOTE      : the run was $1; steps after the last one below did not run"
        echo; echo "summary ($R_DONE steps, $R_FAILS not passed)"; cat "$R_TMP/summary"
        cat "$R_TMP/body"
        echo; echo "end of report"
    } | report_redact > "$REPORT"
    rm -rf "$R_TMP"
    ip=$(hostname -I 2>/dev/null | cut -d' ' -f1)
    echo
    echo "Report: $REPORT ($(( ($(stat -c %s "$REPORT") + 1023) / 1024 )) KB)"
    echo "To copy it to Windows, run this in a Windows terminal, in the folder where you want it:"
    echo "  scp $(id -un)@${ip:-POWEREDGE-IP}:$REPORT ."
    echo "Then send that file."
}

# Step mode: the report runs each step as "sh phaseN_report.sh --step <function>" (so a time limit can stop it and
# everything it started). Then only that function runs, in the engine folder.
if [ "$1" = --step ]; then
    R_ONLY=$2
    report_begin() { :; }
    report_end() { exit 0; }
    report_step() { [ "$4" = "$R_ONLY" ] || return 0; cd "$ENGINE" || exit 1; "$4"; exit $?; }
fi
