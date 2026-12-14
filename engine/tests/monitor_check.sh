#!/bin/sh
# monitor_check.sh: find out why the Listen tab has no sound
# Checks:   [monitor] config, ffmpeg and its encoders, Icecast reachable, the source password (sends 2 s of test tone to a
#           scratch mount), what ompxd says about the feed, and /listen.mp3
# Runs on:  the PowerEdge                    Goes on air: no (the test tone goes to /ompx-check.mp3 on Icecast only)
# Usage:    sh tests/monitor_check.sh   (env: CONF=/etc/ompx/ompxd.conf, PORT=8080)
CONF=${CONF:-/etc/ompx/ompxd.conf}; PORT=${PORT:-8080}
ok() { echo "  ok    $1"; }; bad() { echo "  FAIL  $1"; echo "        -> $2"; F=1; }
F=0
val() { sed -n '/^\[monitor\]/,/^\[/p' "$CONF" | sed -n "s/^$1[ ]*=[ ]*//p" | head -n 1; }
echo "oMPX listen check"
[ "$(val enabled)" = true ] && ok "[monitor] enabled=true" || bad "[monitor] is not enabled in $CONF" "add the [monitor] section from etc/ompxd.conf (install.sh never overwrites your config), set enabled=true, host, port, mount, password; restart ompxd"
HOST=$(val host); HOST=${HOST:-127.0.0.1}; IPORT=$(val port); IPORT=${IPORT:-8000}; MOUNT=$(val mount); MOUNT=${MOUNT:-/ompx-monitor.mp3}
FF=$(val ffmpeg); FF=${FF:-ffmpeg}; PW=$(val password); PWF=$(val password_file)
[ -z "$PW" ] && [ -n "$PWF" ] && PW=$(head -n 1 "$PWF" 2>/dev/null)
command -v "$FF" >/dev/null && ok "$FF found" || bad "$FF not found" "sudo apt-get install ffmpeg"
CODEC=$(val codec); CODEC=${CODEC:-mp3}; ENC=libmp3lame; [ "$CODEC" = opus ] && ENC=libopus
"$FF" -hide_banner -encoders 2>/dev/null | grep -q " $ENC " && ok "ffmpeg has the $ENC encoder" || bad "ffmpeg has no $ENC encoder" "install a full ffmpeg build (Debian's has it)"
curl -s -o /dev/null --max-time 3 "http://$HOST:$IPORT/status-json.xsl" && ok "Icecast answers on $HOST:$IPORT" || bad "no answer from Icecast on $HOST:$IPORT" "sudo apt-get install icecast2; start it; check host and port in [monitor]"
[ -n "$PW" ] && ok "source password is set" || bad "no source password" "set password= or password_file= in [monitor]"
CT=audio/mpeg; FMT=mp3; [ "$CODEC" = opus ] && CT=audio/ogg && FMT=ogg
if "$FF" -v error -f lavfi -i "sine=frequency=1000:duration=2" -c:a "$ENC" -f $FMT -content_type $CT -password "$PW" "icecast://source@$HOST:$IPORT/ompx-check.$FMT" 2>/tmp/monitor-check.err; then ok "Icecast accepted the source password (2 s test tone sent to /ompx-check.$FMT)"
else bad "Icecast refused the test tone: $(tail -n 1 /tmp/monitor-check.err)" "401 = wrong <source-password> in icecast.xml; also check the user is 'source' and the mount is allowed"; fi
echo "  what ompxd says (needs a login cookie, so only the page shows it): Listen tab -> 'Feed to Icecast'"
R=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 "http://127.0.0.1:$PORT/listen.mp3")
case "$R" in 401) ok "/listen.mp3 asks for a login (correct)";; 404) bad "/listen.mp3 is 404" "the feed is off or ompxd is an old build: [monitor] enabled=true, rebuild, install.sh";; 000) bad "/listen.mp3 gave no answer" "is ompxd running on port $PORT?";; *) ok "/listen.mp3 answered $R";; esac
[ "$F" = 0 ] && echo "all checks passed" || echo "some checks FAILED"
exit $F
