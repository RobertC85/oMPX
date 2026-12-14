#!/bin/sh
# go_live.sh: install ompxd as the on-air boot service and check it
# Checks:   the operator answers at each step; everything goes into ~/ompx-reports/ompx-golive-<date>.txt
# Needs:    built obj/ompxd, sudo, libJMPX, the Juli@ (check mode: none of sudo, libJMPX, Juli@)
# Runs on:  PowerEdge                      Goes on air: YES (check: no, changes nothing)
# Usage:    sh tests/go_live.sh [check]   (env: DEVICE=hw:1,0, JMPX_SRC=~/src/JMPX)
#
# Installs ompxd as the boot service with the settings from the first-air runs, starts it,
# checks it, and sets up the web UI password and (optionally) the kiosk screen. THE PROGRAMME GOES ON AIR.
# Run as your normal user; it uses sudo where needed. "check" only does the checks and the report (e.g. after a reboot).
# Steps:
#   0. checks: the Juli@ is there and free (Stereo Tool, mplayer gone), no test ompxd running
#   1. build and install /opt/ompx, the service (start at boot) and its supervisor (starts ompxd again if it exits)
#   2. /etc/ompx/ompxd.conf: the shipped config with this station's output, pilot, PS and processing from
#      ~/ompx-firstair.conf; an older one is kept in /var/lib/ompx/config-history
#   3. the web UI password
#   4. start the service: the programme goes on air; status for 20 s
#   5. questions: stereo, RDS, sound, the web UI from another computer
#   6. optional: the automatic restart (ompxd is killed on purpose; the carrier is quiet for a few seconds)
#   7. optional: the kiosk screen on this machine's display (tests/setup_kiosk.sh)
# Writes everything into ~/ompx-reports/ompx-golive-<date>.txt to send back.
cd "$(dirname "$0")/.." || exit 1
. tests/report_lib.sh
MODE=${1:-all}
JMPX_SRC=${JMPX_SRC:-$HOME/src/JMPX}
REPORT=$REPORT_DIR/ompx-golive-$(date +%Y%m%d-%H%M%S).txt
T=/tmp/golive; LOG=$T.log; mkdir -p "$REPORT_DIR"; : > "$LOG"
CONF=/etc/ompx/ompxd.conf; STATUS=/run/ompx/status.json

say() { echo "$*"; echo "$*" >> "$LOG"; }
note() { echo "$*" >> "$LOG"; }
ask() { printf '\n%s\n> ' "$1"; ans=; read -r ans || ans=q; note ""; note "Q: $1"; note "A: $ans"; }
yes() { case "$ans" in y|Y|yes|YES|Yes) return 0 ;; esac; return 1; }
st() {   # one status line from the service's status file
    [ -s $STATUS ] || { echo "(no status file yet)"; return; }
    python3 -c "
import json; j = json.load(open('$STATUS')); r = j.get('rds', {}); p = j['primary']
print('%s | source %s%s (%s, buffer %s s) | PS %r | RT %r | composite peak %s | xruns %s | late %s | load %.0f %% | rt sched %s' % (
    j['state'], j['active_source'], '' if j.get('mode', 'auto') == 'auto' else ' (held)', p.get('state'), p.get('buffer_s'), r.get('ps'), r.get('rt'),
    j['composite_peak'], j['output_xruns'], j['late_blocks'], 100 * j['dsp_load_avg'], j.get('realtime_sched')))" 2>&1
}
ip() { hostname -I 2>/dev/null | cut -d' ' -f1; }

finish() {
    trap - INT TERM HUP
    {
        echo "oMPX go-live report"
        echo "date      : $(date '+%Y-%m-%d %H:%M:%S %Z (UTC%z)')"
        echo "mode      : $MODE"
        echo "installed : $(/opt/ompx/bin/ompxd --version 2>&1 | head -n 1)"
        echo "built     : $(obj/ompxd --version 2>&1 | head -n 1)"
        pkg=$(ls -t "$HOME"/ompx-golive*.tgz 2>/dev/null | head -n 1)
        [ -n "$pkg" ] && echo "package   : $(md5sum < "$pkg" | cut -d' ' -f1)  $(stat -c %s "$pkg") bytes  ($pkg)"
        echo "system    : $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-unknown}"), kernel $(uname -srm), up $(uptime -p 2>/dev/null)"
        echo "address   : $(ip)"
        echo; echo "==== the session (questions and answers)"; cat "$LOG"
        echo; echo "==== service"; /etc/init.d/ompxd status 2>&1 | head -n 3 | cut -c1-300
        echo "boot links: $(ls /etc/rc2.d/ 2>/dev/null | grep -i ompx | tr '\n' ' ')"
        echo "processes : $(ps -eo pid,user,ni,rtprio,pcpu,rss,etime,args 2>/dev/null | grep -E 'ompxd|ompxd-run|chromium|firefox|stereo|mplayer' | grep -v grep | cut -c1-150 | sed 's/^/\n  /' | tr -d '\0')"
        echo "listening : $(ss -ltnp 2>/dev/null | grep ':8080' | head -n 2)"
        echo "files     :"; ls -l /etc/ompx /var/lib/ompx/config-history 2>&1 | head -n 20 | sed 's/^/  /'
        [ -s $STATUS ] && { echo; echo "==== status ($STATUS)"; cat $STATUS; }
        for f in /var/log/ompx/supervisor.log /var/log/ompx/ompxd.log /var/log/ompx/events.log; do
            [ -s "$f" ] && { echo; echo "==== $f (last 80 lines)"; tail -n 80 "$f"; }
        done
        echo; echo "==== $CONF (without comments)"; grep -v '^#' $CONF 2>/dev/null | grep -v '^$'
        k=$(awk -F= '/^NODM_USER=/ {gsub(/"/, "", $2); print $2}' /etc/default/nodm 2>/dev/null)
        [ -n "$k" ] && { echo; echo "==== openbox autostart of $k"; sudo -n cat "$(getent passwd "$k" | cut -d: -f6)/.config/openbox/autostart" 2>&1 | head -n 40; }
        echo; echo "==== memory"; free -m
        echo; echo "end of report"
    } | report_redact > "$REPORT"
    echo; echo "Report: $REPORT"
    echo "To copy it to Windows, run this in a Windows terminal, in the folder where you want it:"
    echo "  scp $(id -un)@$(ip):$REPORT ."
    echo "Then send that file."
    exit 0
}
trap 'say "(stopped with Ctrl-C)"; finish' INT TERM HUP

say "oMPX go-live, $(date '+%Y-%m-%d %H:%M'), $(obj/ompxd --version 2>&1 | head -n 1)"
if [ "$MODE" = check ]; then
    say "Checks only: nothing is changed."
    say "status: $(st)"
    ask "Is the station on air normally (stereo, RDS, sound)? Anything to note?"
    ask "Does the web UI open from another computer at http://$(ip):8080/ ?"
    finish
fi

# ---- 0. checks
[ -x obj/ompxd ] || { say "obj/ompxd is missing: build it first (see the guide)."; exit 1; }
sudo -v || { say "This needs sudo."; exit 1; }
CARD=$(awk '/Juli/ {print $1; exit}' /proc/asound/cards 2>/dev/null)
if [ -z "$DEVICE" ]; then
    [ -n "$CARD" ] || { say "No Juli@ in /proc/asound/cards. Set DEVICE=hw:N,0."; cat /proc/asound/cards; exit 1; }
    DEVICE=hw:$CARD,0
else CARD=$(echo "$DEVICE" | sed -n 's/^.*hw:\([0-9]*\).*$/\1/p'); fi
say "Card: $DEVICE ($(sed -n "s/^ *${CARD:-x} \[.*\]: //p" /proc/asound/cards | head -n 1))"
others=$(ps -eo pid,args | grep -iE 'stereo_tool|stereotool|mplayer' | grep -v grep)
[ -n "$others" ] && { say "Still running (the old chain); stop and remove them first:"; say "$others"; exit 1; }
if pgrep -f ompxd-run > /dev/null; then
    say "The oMPX service is already running. This script reinstalls and restarts it (the carrier is quiet for a few seconds)."
elif pgrep -x ompxd > /dev/null; then say "An ompxd is running (pid $(pgrep -x ompxd | tr '\n' ' ')), probably a test: stop it first."; exit 1
elif command -v fuser > /dev/null && [ -n "$CARD" ] && fuser /dev/snd/pcmC${CARD}D0p > /dev/null 2>&1; then
    say "Something is using the card's output (pid $(fuser /dev/snd/pcmC${CARD}D0p 2>/dev/null)): stop it first."; exit 1
fi
ask "This installs oMPX as the service that starts at boot and PUTS THE PROGRAMME ON AIR. Type GO to start, anything else to stop:"
[ "$ans" = GO ] || [ "$ans" = go ] || { say "Not started."; finish; }

# ---- 1. install
say ""; say "1. Build and install (a few minutes)"
[ -f "$JMPX_SRC/build/liblibJMPX.so" ] || { say "libJMPX not found in $JMPX_SRC/build: set JMPX_SRC."; finish; }
sudo JMPX_SRC="$JMPX_SRC" MARCH=core2 ENABLE=1 sh install.sh > $T-install.log 2>&1
rc=$?; tail -n 5 $T-install.log | while read -r l; do say "  $l"; done
[ $rc -eq 0 ] || { say "The install failed (exit $rc). Its log:"; cat $T-install.log >> "$LOG"; finish; }
say "  installed: $(/opt/ompx/bin/ompxd --version)"

# ---- 2. config
say ""; say "2. The config ($CONF)"
FA=$HOME/ompx-firstair.conf
get() { awk -v s="[$2]" -v k="$3" '/^\[/ { in_s = ($0 == s); next } in_s && index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$1"; }
sets="output/type=alsa|output/device=$DEVICE|output/right_channel=mpx|output/latency_ms=150"
if [ -s "$FA" ]; then
    say "  taking the station's settings from the last first-air run ($FA)"
    for kv in output/gain_db mpx/pilot_level processing/drive_db band3/threshold_dbfs band3/ratio band3/attack_ms band3/release_ms \
              rds/ps rds/ps_mode rds/ps_text rds/ps_text_default primary/url rds/rt_source rds/rt_url; do
        v=$(get "$FA" "${kv%%/*}" "${kv#*/}"); [ -n "$v" ] || [ "$kv" = rds/ps_text_default ] && sets="$sets|$kv=$v"
    done
else say "  no $FA: using the shipped settings (output gain 0 dB, pilot 9 %, processing 3)"; fi
OLDIFS=$IFS; IFS='|'; set -- $sets; IFS=$OLDIFS
sh tests/conf_set.sh etc/ompxd.conf "$@" > $T.conf
obj/ompxd -c $T.conf --check-config > $T-check.txt 2>&1 || { say "The new config was refused:"; cat $T-check.txt | tee -a "$LOG"; finish; }
for kv in "$@"; do note "  $kv"; done
if sudo test -f $CONF && ! sudo cmp -s $CONF $T.conf; then
    keep=/var/lib/ompx/config-history/ompxd.conf.before-golive-$(date +%Y%m%d-%H%M%S)
    say "  An older $CONF is there (from an earlier install). It is kept as $keep and replaced."
    sudo cp -p $CONF "$keep"
fi
sudo install -m 0664 -o root -g ompx $T.conf $CONF && say "  written: output $DEVICE, $(get $T.conf output gain_db) dB trim, pilot $(get $T.conf mpx pilot_level), drive $(get $T.conf processing drive_db) dB, PS '$(get $T.conf rds ps_text)'"

# ---- 3. web UI password
say ""; say "3. The web UI password"
PW=$(get $CONF web password_file); PW=${PW:-/etc/ompx/web.passwd}
if sudo test -s "$PW"; then
    ask "A web UI password is already set. Set a new one? (y/n)"
    yes && { sudo /opt/ompx/bin/ompxd -c $CONF --set-password && note "  (new password set)"; }
else
    say "  Choose a password for the web UI (at least 8 characters). It is not shown or written to the report."
    sudo /opt/ompx/bin/ompxd -c $CONF --set-password || say "  (no password set: run 'sudo /opt/ompx/bin/ompxd --set-password' later)"
fi
sudo test -f "$PW" && sudo chgrp ompx "$PW" && sudo chmod 0660 "$PW"

# ---- 4. start
say ""; say "4. Start the service: the programme goes on air."
ask "Start oMPX now? (y/n)"
yes || { say "Not started. Start it later with: sudo /etc/init.d/ompxd start"; finish; }
sudo /etc/init.d/ompxd restart 2>&1 | tee -a "$LOG"
for i in 1 2 3 4; do sleep 5; say "  $(date +%H:%M:%S) $(st)"; done
grep -q '"realtime_sched":true' $STATUS 2>/dev/null || say "  (real-time scheduling is off: the audio still runs; the report shows why)"

# ---- 5. questions
ask "Stereo light on, and does the receiver scroll the PS and show the song as RadioText?"
ask "How does it sound (same as the last first-air run with processing 3)?"
say ""; say "The web UI: on another computer on the station network open  http://$(ip):8080/  and log in."
say "(On this machine itself it is http://127.0.0.1:8080/ ; the read-only kiosk page is http://127.0.0.1:8080/kiosk )"
ask "Does it open and show the status? Try Settings and Logs too, but don't save anything yet. Anything to note?"

# ---- 6. automatic restart
say ""; say "6. The automatic restart: ompxd is stopped hard on purpose, as if it crashed. The supervisor should start it"
say "   again within a few seconds. The carrier is unmodulated for about 3-5 seconds."
ask "Test it now? (y/n)"
if yes; then
    p=$(pgrep -x ompxd | head -n 1)
    if [ -n "$p" ]; then
        sudo kill -KILL "$p"; say "  killed ompxd (pid $p) at $(date +%H:%M:%S)"
        i=0; while [ $i -lt 30 ]; do sleep 1; i=$((i + 1)); q=$(pgrep -x ompxd | head -n 1); [ -n "$q" ] && [ "$q" != "$p" ] && break; done
        sleep 5; say "  back after about $((i + 5)) s as pid $(pgrep -x ompxd | head -n 1): $(st)"
        tail -n 3 /var/log/ompx/supervisor.log 2>/dev/null | while read -r l; do say "  [$l]"; done
    else say "  no ompxd running?"; fi
fi

# ---- 7. kiosk
say ""; say "7. The kiosk screen: this machine's own display shows the on-air status full screen (no mouse or keyboard"
say "   needed). It replaces what the desktop starts now (Stereo Tool's window is gone anyway)."
ask "Set up the kiosk screen now? (y/n)"
if yes; then sudo sh tests/setup_kiosk.sh 2>&1 | tee -a "$LOG"; fi

say ""; say "oMPX is the on-air service now. It starts at boot and is started again if it stops."
say "  status:  /etc/init.d/ompxd status        stop: sudo /etc/init.d/ompxd stop        web UI: http://$(ip):8080/"
say "When convenient, reboot once to check the start at boot, then run:  sh tests/go_live.sh check"
finish
