#!/bin/sh
# first_air.sh: the guided first time on air, setting the transmitter level
# Checks:   the operator answers at each step; everything goes into ~/ompx-reports/ompx-firstair-<date>.txt
# Needs:    built obj/ompxd, the Juli@, a modulation meter, an FM receiver (DRY_RUN=1: none of these)
# Runs on:  PowerEdge (DRY_RUN=1: both)    Goes on air: YES (DRY_RUN=1: no)
# Usage:    sh tests/first_air.sh   (env: DRY_RUN=1, DEVICE, START_GAIN, PILOT, SOUND, PS_TEXT, STREAM_URL, RT_URL, STEPS, GAIN)
#
# The composite goes out of the Juli@ into the transmitter's MPX input, step by step. EVERYTHING THIS SENDS GOES ON
# AIR. Nothing changes /etc/ompx or the system.
# Steps:
#   0. checks: the Juli@ is there and free, no other ompxd runs (nothing goes on air yet)
#   1. the card opens at 192 kHz and sends nothing: the carrier stays unmodulated, as when nothing is connected
#   2. level: 1 kHz mono + pilot = 100 %, starting well below full scale; the operator raises it until the
#      modulation meter reads 100 % (75 kHz). The trim found is the [output] gain_db for the config.
#   3. pilot alone (meter about 9 %, stereo light; the pilot level can be changed here), half level (meter about
#      50 %), left only, right only
#   4. the real programme with processing and RDS, at that trim, for as long as the operator likes; the operator can
#      switch between three processing settings (1 gentle, 2 louder, 3 loudest) to compare them on air, and change
#      the scrolling PS text
#   When it ends (also on Ctrl-C) the card goes quiet: an unmodulated carrier again.
# Writes everything into ~/ompx-reports/ompx-firstair-<date>.txt to send back.
# Options (environment):
#   DEVICE=hw:1,0      the card (default: the Juli@ found in /proc/asound/cards)
#   START_GAIN=-24     the level step's first trim, dB below full scale
#   PILOT=9            the pilot level in % (0..15, usually 8..10); it can also be changed in step 3
#   SOUND=3            the processing setting step 4 starts with: 1 gentle, 2 louder, 3 loudest
#   PS_TEXT="..."      the scrolling PS text (default: ps_text in etc/ompxd.conf, the station name); it can also be
#                      changed in step 4. {ps} = the 8-character PS, {rt} = the RadioText (song) on air now
#   STREAM_URL=...  RT_URL=...   the programme and the RDS text source (RT_URL= for none)
#   STEPS="level checks programme"   run only some of steps 2-4 (GAIN=-12 then sets the trim for 3 and 4)
#   DRY_RUN=1          write to /tmp/firstair-*.wav instead of the card: nothing goes on air (for testing this script)
cd "$(dirname "$0")/.." || exit 1
. tests/report_lib.sh

STREAM_URL=${STREAM_URL-http://waxradioindy.com:8010/transmitter}
RT_URL=${RT_URL-https://azura.waxradioindy.com/api/nowplaying_static/waxzplayout.txt}
START_GAIN=${START_GAIN:--24}
PILOT=${PILOT:-9}
PS_TEXT=${PS_TEXT-}
ps_ok() {   # ps_ok TEXT: usable as ps_text?
    case "$1" in *"|"*) echo "  The PS text cannot contain |"; return 1 ;; esac
    [ ${#1} -le 128 ] || { echo "  The PS text is ${#1} characters; at most 128"; return 1; }
    [ -n "$(echo "$1" | tr -d ' ')" ] || { echo "  The PS text is empty"; return 1; }
}
[ -z "$PS_TEXT" ] || ps_ok "$PS_TEXT" || exit 1
case "$PILOT" in ''|*[!0-9.]*|.) echo "PILOT must be a number (%), 0..15"; exit 1 ;; esac
awk "BEGIN { exit !($PILOT <= 15) }" || { echo "PILOT must be 0..15 %"; exit 1; }
# audio levels for 100 % and 50 % total with this pilot
aud() { AUD=$(awk "BEGIN { printf \"%g\", 100 - $PILOT }"); HALF=$(awk "BEGIN { printf \"%g\", 50 - $PILOT }"); }
aud
STEPS=${STEPS:-level checks programme}
REPORT=$REPORT_DIR/ompx-firstair-$(date +%Y%m%d-%H%M%S).txt
T=/tmp/firstair; LOG=$T.log; SG=; E=; mkdir -p "$REPORT_DIR"
rm -f $T.log $T.conf $T-status.txt $T-sg.conf $T-sg.out $T-sg.log $T.fifo $T.json $T-prog.log $T-events.log $T-sg.wav $T-prog.wav $T.on $T-base.conf
: > "$LOG"

say() { echo "$*"; echo "$*" >> "$LOG"; }
note() { echo "$*" >> "$LOG"; }
# ask <question>: the answer goes to $ans and into the report
ask() { printf '\n%s\n> ' "$1"; ans=; read -r ans || ans=q; note ""; note "Q: $1"; note "A: $ans"; }
want() { case " $STEPS " in *" $1 "*) return 0 ;; esac; return 1; }

finish() {   # stop whatever is on air, write the report
    trap - INT TERM HUP
    rm -f $T.on
    if [ -n "$SG" ] && kill -0 "$SG" 2>/dev/null; then echo quit >&3 2>/dev/null; sleep 1; kill "$SG" 2>/dev/null; wait "$SG" 2>/dev/null; fi
    exec 3>&- 2>/dev/null
    if [ -n "$E" ] && kill -0 "$E" 2>/dev/null; then kill "$E" 2>/dev/null; i=0; while kill -0 "$E" 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i + 1)); done; kill -9 "$E" 2>/dev/null; fi
    say ""; say "The card is quiet now: the transmitter carries an unmodulated carrier. ${1:-}"
    {
        echo "oMPX first-air report"
        echo "date      : $(date '+%Y-%m-%d %H:%M:%S %Z (UTC%z)')"
        echo "ompxd     : $(obj/ompxd --version 2>&1 | head -n 1)"
        pkg=$(ls -t "$HOME"/ompx-firstair*.tgz 2>/dev/null | head -n 1)
        [ -n "$pkg" ] && echo "package   : $(md5sum < "$pkg" | cut -d' ' -f1)  $(stat -c %s "$pkg") bytes  ($pkg)"
        echo "system    : $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-unknown}"), kernel $(uname -srm)"
        echo "device    : ${DEVICE:-none}${DRY_RUN:+ (DRY RUN: nothing went on air)}"
        echo "steps     : $STEPS"
        echo "trim found: ${GAIN:-none}"
        echo "pilot     : $PILOT %"
        echo; echo "==== the session (questions and answers)"; cat "$LOG"
        for f in $T-sg.out $T-sg.log $T-prog.log $T-events.log; do [ -s "$f" ] && { echo; echo "==== $f"; tail -n 150 "$f"; }; done
        [ -s $T.json ] && { echo; echo "==== last status ($T.json)"; cat $T.json; }
        [ -n "$CARD" ] && { echo; echo "==== amixer -c $CARD contents"; amixer -c "$CARD" contents 2>&1 | head -n 120; }
        echo; echo "==== /proc/asound/cards"; cat /proc/asound/cards 2>&1
        echo; echo "end of report"
    } | report_redact > "$REPORT"
    ip=$(hostname -I 2>/dev/null | cut -d' ' -f1)
    echo; echo "Report: $REPORT"
    echo "To copy it to Windows, run this in a Windows terminal, in the folder where you want it:"
    echo "  scp $(id -un)@${ip:-POWEREDGE-IP}:$REPORT ."
    echo "Then send that file."
    exit 0
}
trap 'finish "(stopped with Ctrl-C)"' INT TERM HUP

# sg <command>: send one command to the signal generator and show its answer
sg() {
    n=$(wc -l < $T-sg.out); echo "$1" >&3; i=0
    while [ "$(wc -l < $T-sg.out)" -le "$n" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
    tail -n +$((n + 1)) $T-sg.out | while read -r l; do say "  [$l]"; done
    kill -0 "$SG" 2>/dev/null || { say "The signal generator stopped. Its log:"; tail -n 20 $T-sg.log; finish "(the signal generator failed)"; }
}

# ---- 0. checks (nothing on air yet)
say "oMPX first time on air, $(date '+%Y-%m-%d %H:%M'), $(obj/ompxd --version 2>&1 | head -n 1)"
[ -x obj/ompxd ] || { say "obj/ompxd is missing: build it first (see the guide)."; exit 1; }
if [ -n "$DRY_RUN" ]; then
    say "DRY RUN: the signals go to $T-sg.wav and $T-prog.wav, nothing goes on air."
    OUT="type=wav
path=$T-sg.wav"; OUTP="type=wav
path=$T-prog.wav"
else
    CARD=$(awk '/Juli/ {print $1; exit}' /proc/asound/cards 2>/dev/null)
    if [ -z "$DEVICE" ]; then
        [ -n "$CARD" ] || { say "No Juli@ in /proc/asound/cards:"; cat /proc/asound/cards; say "Set DEVICE=hw:N,0 to choose a card."; exit 1; }
        DEVICE=hw:$CARD,0
    else CARD=$(echo "$DEVICE" | sed -n 's/^.*hw:\([0-9]*\).*$/\1/p'); fi
    say "Card: $DEVICE ($(sed -n "s/^ *${CARD:-x} \[.*\]: //p" /proc/asound/cards | head -n 1))"
    if pgrep -x ompxd > /dev/null; then say "Another ompxd is running (pid $(pgrep -x ompxd | tr '\n' ' ')): stop it first."; exit 1; fi
    if command -v fuser > /dev/null && [ -n "$CARD" ] && fuser /dev/snd/pcmC${CARD}D0p > /dev/null 2>&1; then
        say "Something is using the card's output now (pid $(fuser /dev/snd/pcmC${CARD}D0p 2>/dev/null)), e.g. Stereo Tool: stop it first."; exit 1
    fi
    OUT="type=alsa
device=$DEVICE
latency_ms=150"; OUTP=$OUT
fi
echo
echo "EVERYTHING FROM HERE ON GOES ON AIR through the transmitter (test tones, then the programme)."
echo "Have the modulation meter and a stereo FM receiver with RDS (a car radio is fine) ready."
ask "Type GO to start, anything else to stop:"
[ "$ans" = GO ] || [ "$ans" = go ] || { say "Not started."; exit 0; }

# ---- 1-3. test signals
if want level || want checks; then
    printf '[engine]\nlog_file=%s\n[primary]\ntype=tone\n[output]\n%s\nright_channel=mpx\ngain_db=%s\n[mpx]\npilot_level=%s\n' \
        "$T-sg.log" "$OUT" "${GAIN:-$START_GAIN}" "$(awk "BEGIN { print $PILOT / 100 }")" > $T-sg.conf
    obj/ompxd -c $T-sg.conf --check-config > /dev/null || { obj/ompxd -c $T-sg.conf --check-config; exit 1; }
    mkfifo $T.fifo || exit 1; : > $T-sg.out
    obj/ompxd -c $T-sg.conf --siggen < $T.fifo > $T-sg.out 2>&1 & SG=$!
    exec 3> $T.fifo
    i=0; while ! grep -q '^ready\|^error' $T-sg.out && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
    cat $T-sg.out | while read -r l; do say "  [$l]"; done
    grep -q '^ready' $T-sg.out || { say "The card did not open. Log:"; tail -n 20 $T-sg.log; finish "(the card did not open)"; }
    l=$(grep -m1 "playback" $T-sg.log | sed "s/^.*INFO  //"); [ -n "$l" ] && say "  [$l]"
    say ""
    say "1. The card is open and sends nothing: the meter should read 0 and a receiver should hear silence."
    ask "Meter reading and what the receiver hears (Enter = as expected, q = stop):"
    [ "$ans" = q ] && finish
fi

G=${GAIN:-$START_GAIN}
if want level; then
    say ""
    say "2. Level. A 1 kHz tone in both channels plus the pilot: $AUD % + $PILOT % = 100 % modulation once the level is right."
    say "   It starts at $G dB, below the right level. Type the meter reading (in %, e.g. 40) to jump towards 100 %,"
    say "   or + / ++ (1 / 3 dB up), - / -- (1 / 3 dB down). Press Enter alone when the meter reads 100 % (75 kHz)."
    say "   If 0 dB is not enough, turn up the exciter's MPX input level and carry on here."
    sg "gain $G"; sg "mono $AUD"
    while :; do
        ask "Meter reading at $G dB (number, + ++ - --, Enter = 100 % now, q = stop):"
        case "$ans" in
        q) finish ;;
        "") break ;;
        +|++|-|--) d=$(case "$ans" in +) echo 1 ;; ++) echo 3 ;; -) echo -1 ;; --) echo -3 ;; esac) ;;
        *[!0-9.]*|.) say "  (a number, + ++ - --, Enter or q)"; continue ;;
        *)  if awk "BEGIN { exit !($ans <= 0) }"; then say "  (0 % means no modulation: check the cable and the exciter's input)"; continue; fi
            # towards 100 %, at most 6 dB up in one go (a misread meter must not overshoot far)
            d=$(awk "BEGIN { d = 20 * log(100 / $ans) / log(10); if (d > 6) d = 6; printf \"%.1f\", d }")
            say "  $ans % at $G dB: changing by $d dB" ;;
        esac
        G=$(awk "BEGIN { g = $G + $d; if (g > 0) g = 0; if (g < -60) g = -60; printf \"%.1f\", g }")
        [ "$G" = 0.0 ] && say "  (0 dB is the most from this side: if the meter is still low, turn up the exciter's input level)"
        sg "gain $G"
    done
    GAIN=$G; say "  Level set: trim $GAIN dB gives 100 % with this meter."
fi
GAIN=${GAIN:-$G}

if want checks; then
    sg "gain $GAIN"
    say ""; say "3a. The pilot alone ($PILOT %)."
    sg "pilot"
    ask "Meter reading (about $PILOT % expected), and is the receiver's stereo light on?"
    [ "$ans" = q ] && finish
    say "   The pilot level can be changed here: 8 to 10 % is the usual range (the US rule), 9 % the usual setting."
    while :; do
        ask "Pilot level: Enter keeps $PILOT %, or type a new level in % (e.g. 9.5), q = stop:"
        case "$ans" in
        q) finish ;;
        "") break ;;
        *[!0-9.]*|.) say "  (a number in %, Enter or q)"; continue ;;
        esac
        if ! awk "BEGIN { exit !($ans >= 1 && $ans <= 15) }"; then say "  (1 to 15 %)"; continue; fi
        PILOT=$(awk "BEGIN { printf \"%g\", $ans }"); aud
        sg "pilotlevel $PILOT"
        ask "Meter reading now (about $PILOT % expected), and is the stereo light on?"
        [ "$ans" = q ] && finish
    done
    say ""; say "3b. Half level: 1 kHz $HALF % + pilot $PILOT % = 50 %."
    sg "mono $HALF"
    ask "Meter reading (about 50 % expected)?"
    [ "$ans" = q ] && finish
    say ""; say "3c. Left channel only (1 kHz $AUD % + pilot $PILOT %)."
    sg "left $AUD"
    ask "Does the tone come only from the LEFT speaker (or headphone)? Meter reading (about 100 %)?"
    [ "$ans" = q ] && finish
    say ""; say "3d. Right channel only."
    sg "right $AUD"
    ask "Does the tone come only from the RIGHT speaker? Meter reading?"
    [ "$ans" = q ] && finish
fi
if [ -n "$SG" ]; then
    echo quit >&3; i=0; while kill -0 "$SG" 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i + 1)); done
    tail -n 1 $T-sg.out | while read -r l; do say "  [$l]"; done
    exec 3>&-; wait "$SG" 2>/dev/null; SG=
fi

# ---- 4. the programme
# processing settings to compare on air (each sets all the keys it changes, so it does not depend on etc/ompxd.conf)
HF_OLD="band3/threshold_dbfs=-34 band3/ratio=2.5 band3/attack_ms=5 band3/release_ms=150"
HF_NEW="band3/threshold_dbfs=-40 band3/ratio=4 band3/attack_ms=2 band3/release_ms=80"
sound_name() { case $1 in 1) echo "gentle (as in the first runs)" ;; 2) echo "louder" ;; 3) echo "loudest" ;; esac; }
sound_sets() { case $1 in 1) echo "processing/drive_db=8 $HF_OLD" ;; 2) echo "processing/drive_db=14 $HF_NEW" ;; 3) echo "processing/drive_db=16 $HF_NEW" ;; esac; }
SOUND=${SOUND:-3}
case "$SOUND" in 1|2|3) ;; *) echo "SOUND must be 1, 2 or 3"; exit 1 ;; esac
if want programme; then
    say ""
    say "4. The programme: $STREAM_URL with processing and RDS, at trim $GAIN dB, pilot $PILOT %. No SCA or DSCA."
    say "   Processing: $SOUND = $(sound_name $SOUND). You can switch between 1 (gentle), 2 (louder) and 3 (loudest) while it plays."
    say "   You can also change the scrolling PS text while it plays (p)."
    ask "Put the programme on air now? (y/n)"
    [ "$ans" = y ] || [ "$ans" = Y ] || finish
    # the shipped config, with this session's input, output, RDS and the chosen processing
    awk -v out="$OUTP" -v gain="$GAIN" -v pilot="$(awk "BEGIN { print $PILOT / 100 }")" -v url="$STREAM_URL" -v rt="$RT_URL" -v T="$T" '
        function flush() {
            if (sec == "engine") printf "rt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s-prog.log\n", T, T
            if (sec == "primary") printf "type=stream\nurl=%s\n", url
            if (sec == "backup") print "type=silence"
            if (sec == "failover") printf "event_log=%s-events.log\n", T
            if (sec == "mpx") printf "pilot_level=%s\n", pilot
            if (sec == "output") printf "%s\nright_channel=mpx\ngain_db=%s\n", out, gain
            if (sec == "rds") { print "ps=WAXZ\nps_mode=scroll"
                                if (rt != "") printf "rt_source=url\nrt_url=%s\n", rt; else print "rt_source=none" }
            if (sec == "sca" || sec == "dsca") print "enabled=false"
        }
        /^\[/ { flush(); sec = substr($0, 2, index($0, "]") - 2); print; next }
        /^[a-z_0-9]+=/ { k = substr($0, 1, index($0, "=") - 1)
            if ((sec == "engine" && k ~ /^(rt_priority|lock_memory|status_file|log_file)$/) || sec == "primary" || sec == "backup" ||
                (sec == "failover" && k == "event_log") || sec == "output" || (sec == "mpx" && k == "pilot_level") || (sec == "rds" && k ~ /^(ps|ps_mode|rt_source|rt_url)$/) ||
                ((sec == "sca" || sec == "dsca") && k == "enabled")) next }
        { print }
        END { flush() }' etc/ompxd.conf > $T-base.conf
    st() {   # one status line from the status file
        [ -s $T.json ] || { echo "(no status yet)"; return; }
        python3 -c "
import json; j = json.load(open('$T.json')); r = j.get('rds', {}); p = j['primary']
print('source %s (%s, buffer %s s) | PS %r | RT %r | composite peak %s | output xruns %s | late %s | load %.0f %%' % (
    j['active_source'], p.get('state'), p.get('buffer_s'), r.get('ps'), r.get('rt'), j['composite_peak'], j['output_xruns'],
    j['late_blocks'], 100 * j['dsp_load_avg']))" 2>&1
    }
    conf_get() {   # conf_get SECTION KEY: the value in $T.conf
        awk -v s="[$1]" -v k="$2" '/^\[/ { in_s = ($0 == s); next } in_s && index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' $T.conf
    }
    # start_prog N: the programme with processing setting N (stops the one playing first)
    start_prog() {
        if [ -n "$E" ] && kill -0 "$E" 2>/dev/null; then kill "$E"; i=0; while kill -0 "$E" 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i + 1)); done; fi
        if [ -n "$PS_TEXT" ]; then sh tests/conf_set.sh $T-base.conf $(sound_sets $1) "rds/ps_text=$PS_TEXT" "rds/ps_text_default=" > $T.conf
        else sh tests/conf_set.sh $T-base.conf $(sound_sets $1) > $T.conf; fi
        PSNOW=$(conf_get rds ps_text); PSDEF=$(conf_get rds ps_text_default)
        obj/ompxd -c $T.conf --check-config > /dev/null || { obj/ompxd -c $T.conf --check-config; finish "(the programme config was refused)"; }
        cp $T.conf "$HOME/ompx-firstair.conf"; rm -f $T.json
        note ""; note "processing $1 ($(sound_name $1)): $(sound_sets $1)"; note "PS text: '$PSNOW'${PSDEF:+ (while there is no song: '$PSDEF')}"
        obj/ompxd -c $T.conf > /dev/null 2>&1 & E=$!
        i=0; while [ ! -s $T.json ] && kill -0 $E 2>/dev/null && [ $i -lt 100 ]; do sleep 0.2; i=$((i + 1)); done
        kill -0 $E 2>/dev/null || { say "ompxd stopped. Its log:"; tail -n 20 $T-prog.log; finish "(ompxd did not start)"; }
        SOUND=$1
    }
    start_prog $SOUND
    note ""; note "programme config ($HOME/ompx-firstair.conf):"; grep -v '^#' $T.conf | grep -v '^$' >> "$LOG"
    : > $T.on
    ( while [ -f $T.on ]; do sleep 30; [ -f $T.on ] && echo "$(date +%H:%M:%S) [$SOUND] $(st)" >> $T-status.txt; done ) & W=$!
    l=$(grep -m1 "playback" $T-prog.log | sed "s/^.*INFO  //"); [ -n "$l" ] && say "  [$l]"
    say "  On air. The stream needs a few seconds to buffer. Status: $(st)"
    ask "Stereo light on? Does the receiver scroll the PS '$PSNOW' and show the song as RadioText?"
    say "  status: $(st)"
    while :; do
        ask "Processing now: $SOUND = $(sound_name $SOUND), PS text '$PSNOW'. How does it sound? Type 1, 2 or 3 to switch processing, p to change the PS text (either makes the carrier go quiet for a few seconds while the stream reconnects), Enter to take it off air:"
        case "$ans" in
        1|2|3) [ "$ans" = "$SOUND" ] && { say "  (already playing)"; continue; }
               say "  switching to $ans = $(sound_name $ans)"; start_prog $ans; sleep 4; say "  status: $(st)" ;;
        p|P) say "  The PS shows 8 characters at a time and scrolls along this text (up to 128 characters)."
             say "  {ps} = '$(conf_get rds ps)', {rt} = the song on air now; e.g. '{ps} {rt}' scrolls the station and the song."
             ask "New PS text (Enter keeps '$PSNOW'):"
             if [ -n "$ans" ] && ps_ok "$ans"; then PS_TEXT=$ans; say "  PS text now '$PS_TEXT'"; start_prog $SOUND; sleep 4; say "  status: $(st)"; fi ;;
        q|"") break ;;
        *) say "  (noted. 1, 2 or 3 to switch, p for the PS text, Enter to end)" ;;
        esac
    done
    say "  status: $(st)"
    rm -f $T.on; kill $W 2>/dev/null; [ -s $T-status.txt ] && { note ""; note "status every 30 s ([processing setting]):"; cat $T-status.txt >> "$LOG"; }
fi
[ -n "$GAIN" ] && say "
For the config later ([output] in /etc/ompx/ompxd.conf):
  type=alsa
  device=${DEVICE:-hw:1,0}
  gain_db=$GAIN
and in [mpx]:
  pilot_level=$(awk "BEGIN { print $PILOT / 100 }")"
want programme && say "and the processing last on air, $SOUND = $(sound_name $SOUND):
$(for kv in $(sound_sets $SOUND); do echo "  [${kv%%/*}] ${kv#*/}"; done)
and the PS text last on air:
  [rds] ps_text=$PSNOW
  [rds] ps_text_default=$PSDEF"
finish
