#!/bin/sh
# phase5_report.sh: the PowerEdge check run, all output in one report file
# Checks:   services, spectrum, SCA pre-emphasis, PS, backups, CPU bench, live stream; each step PASS/FAIL/done in the report
# Needs:    built obj/ompxd, python3, ffmpeg; the live step needs the station stream (internet)
# Runs on:  PowerEdge (VM: LIMIT_X=10)     Goes on air: no (never opens the Juli@)
# Usage:    sh tests/phase5_report.sh   (env: STEPS="services spectrum preemph ps backup bench live", LIMIT_X, STREAM_URL, RT_URL, LIVE_SECS)
#
# All the Phase 5 checks in one go, about 7 minutes on the PowerEdge, safe while on air.
# Writes everything into ~/ompx-reports/ompx-phase5-<date>.txt; the screen shows one line per step.
# Options (environment):
#   STEPS="services spectrum preemph ps backup bench live"   run only these steps
#   STREAM_URL=...  RT_URL=...             the live step's DSCA programme and RDS text source (RT_URL= for none)
#   LIVE_SECS=180                          length of the live step
# Each step has a time limit (last number on its line below); a step that hangs is stopped and reported.
. "$(dirname "$0")/report_lib.sh"

STREAM_URL=${STREAM_URL-http://waxradioindy.com:8010/transmitter}
RT_URL=${RT_URL-https://azura.waxradioindy.com/api/nowplaying_static/waxzplayout.txt}
LIVE_SECS=${LIVE_SECS:-180}

step_services() { sh tests/services_e2e.sh; }

step_spectrum() { sh tests/spectrum_e2e.sh; }

step_preemph() { sh tests/sca_preemph_check.sh; }

step_ps() { sh tests/ps_scroll_check.sh; }

step_backup() { sh tests/backup_e2e.sh; }

step_bench() {
    echo "shipped config:"; obj/ompxd -c etc/ompxd.conf --check-config || { echo "[FAIL] etc/ompxd.conf refused"; return 1; }
    sed -e '/^\[sca\]/,/^\[/ s/^enabled=false/enabled=true/' -e '/^\[dsca\]/,/^\[/ s/^enabled=false/enabled=true/' \
        etc/ompxd.conf > /tmp/p5-bench.conf
    obj/ompxd -c /tmp/p5-bench.conf --bench 30
}

step_live() {
    rm -f /tmp/p5.json /tmp/p5.log /tmp/p5-events.log
    {
        printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=/tmp/p5.json\nlog_file=/tmp/p5.log\n'
        printf '[primary]\ntype=stream\nurl=%s\n[backup]\ntype=tone\n' "$STREAM_URL"
        printf '[failover]\nevent_log=/tmp/p5-events.log\n[output]\ntype=null\n'
        printf '[rds]\npi=0x5717\npty=22\nps=WAXZ\nps_mode=scroll\nps_text=99.9FM Wax Radio Indy .com\n'
        if [ -n "$RT_URL" ]; then printf 'rt_source=url\nrt_url=%s\n' "$RT_URL"; else printf 'rt_source=none\n'; fi
        printf '[sca]\nenabled=true\n[sca_primary]\ntype=tone\n'
        printf '[dsca]\nenabled=true\n[dsca_primary]\ntype=stream\nurl=%s\n[dsca_backup]\ntype=tone\n' "$STREAM_URL"
    } > /tmp/p5.conf
    echo "config (/tmp/p5.conf):"; sed 's/^/  /' /tmp/p5.conf
    obj/ompxd -c /tmp/p5.conf & E=$!
    echo; echo "status every 30 s for $LIVE_SECS s:"
    i=0
    while [ $i -lt "$LIVE_SECS" ]; do
        sleep 30; i=$((i + 30))
        python3 -c "
import json; j = json.load(open('/tmp/p5.json')); d = j['dsca']; s = j['sca']
print('%4d s' % $i, j['active_source'], 'ps %r' % j['rds']['ps'], '| dsca', d['active_source'], d['primary'].get('buffer_s'), repr(d['rt']), d['rt_origin'],
      '| sca', s['active_source'], '| load', j['dsp_load_avg'], '| late', j['late_blocks'], '| rss', j['rss_kb'])" \
            || echo "$i s: no status (ompxd stopped?)"
    done
    echo; echo "last status file:"; cat /tmp/p5.json; echo
    . tests/wait_lib.sh; stop_pid $E ompxd
    echo; echo "log (/tmp/p5.log), without buffer overrun lines ($(grep -c 'buffer overrun' /tmp/p5.log) of those):"
    grep -v 'buffer overrun' /tmp/p5.log | tail -n 200
    echo; echo "events (/tmp/p5-events.log):"; cat /tmp/p5-events.log
}

report_begin 5
report_step services "services end to end"   "about 2 min" step_services 900 'Connection refused|wav @|http @'
report_step spectrum "spectrum plan"         "about 1 min" step_spectrum 600
report_step preemph  "SCA pre-emphasis"      "about 1 min" step_preemph  600
report_step ps       "scrolling PS"          "about 2 min" step_ps       900
report_step backup   "backup stream/files"   "about 3 min" step_backup   900 'Connection refused|wav @|http @'
report_step bench    "CPU with everything on" "30 s"       step_bench    600
report_step live     "live stream as DSCA"   "$((LIVE_SECS / 60)) min" step_live $((LIVE_SECS + 120))
report_end
