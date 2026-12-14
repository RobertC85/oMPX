#!/bin/sh
# scope_check.sh: find out why the Scope / FFT panels show nothing
# Checks:   installed version, [web] scope mode; for scope=bridge: bridge process and log, python3-websockets, capture device, bridge frames, /scope.js and /api/scope through ompxd
# Runs on:  the PowerEdge                    Goes on air: no
# Usage:    sh tests/scope_check.sh   (env: PORT=8080, DEV=hw:1,0)
PORT=${PORT:-8080}; DEV=${DEV:-${OMPX_SCOPE_DEVICE:-hw:1,0}}
ok() { echo "  ok    $1"; }; bad() { echo "  FAIL  $1"; echo "        -> $2"; F=1; }
F=0
echo "oMPX scope check"
V=$(/opt/ompx/bin/ompxd --version 2>&1); echo "  installed: $V   (expect the version in src/version.h; if older, run install.sh again)"
MODE=$(sed -n 's/^scope=\([a-z]*\).*/\1/p' /etc/ompx/ompxd.conf 2>/dev/null | head -n 1); MODE=${MODE:-tap}
echo "  [web] scope=$MODE   (tap = the engine's own composite, no sound-card input; bridge = capture a card input)"
if [ "$MODE" = tap ]; then
    command -v python3 >/dev/null && ok "python3" || bad "python3 missing" "sudo apt-get install python3"
elif [ "$MODE" = off ]; then bad "the scope is off" "set scope=tap in [web] of /etc/ompx/ompxd.conf"
else
[ -x /opt/ompx/bin/ompx-scope-bridge ] && ok "bridge installed" || bad "bridge not installed" "sudo sh install.sh"
python3 -c "import websockets" 2>/dev/null && ok "python3-websockets" || bad "python3-websockets missing" "sudo apt-get install python3-websockets"
command -v arecord >/dev/null && ok "arecord" || bad "arecord missing" "sudo apt-get install alsa-utils"
pgrep -f ompx-scope-bridge >/dev/null && ok "bridge process running" || bad "bridge not running" "sudo /etc/init.d/ompxd restart; then: tail /var/log/ompx/scope-bridge.log"
(ss -ltn 2>/dev/null || netstat -ltn) | grep -q ':8765 ' && ok "bridge listening on 8765" || bad "nothing on port 8765" "see /var/log/ompx/scope-bridge.log"
echo "  last bridge log lines:"; tail -n 4 /var/log/ompx/scope-bridge.log 2>/dev/null | sed 's/^/        /'
arecord -l 2>/dev/null | sed 's/^/        /'
GOT=
for FMT in S16_LE S32_LE; do
    W=2; [ "$FMT" = S32_LE ] && W=4
    N=$(timeout 6 arecord -q -D "$DEV" -t raw -f $FMT -r 192000 -c 2 -d 1 2>/tmp/scope-arecord.err | wc -c)
    if [ "$N" -gt 100000 ]; then ok "capture $DEV at 192 kHz $FMT: $N bytes in 1 s (expect about $((192000 * 2 * W)))"; GOT=1; break
    else echo "        $FMT: $N bytes; arecord said: $(head -n 2 /tmp/scope-arecord.err | tr '\n' ' ')"; fi
done
[ -n "$GOT" ] || bad "no audio from $DEV at 192 kHz in S16_LE or S32_LE" "wrong card (arecord -l; set export OMPX_SCOPE_DEVICE=hw:N,0 in /etc/default/ompxd), the composite is not wired to that input, or the card has no 192 kHz capture; try: arecord -D $DEV --dump-hw-params -d 1 /dev/null"
fi
curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PORT/scope.js" | grep -q 200 && ok "/scope.js served" || bad "/scope.js not served" "ompxd is an old build: rebuild and install.sh"
R=$(curl -s -i -N --max-time 3 -H 'Connection: Upgrade' -H 'Upgrade: websocket' -H 'Sec-WebSocket-Version: 13' -H 'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==' "http://127.0.0.1:$PORT/api/scope" | head -n 1)
case "$R" in *101*) ok "/api/scope upgrades through ompxd";; *) bad "/api/scope answered: ${R:-nothing}" "401 = not logged in / not a kiosk address; 502 = bridge down; 400/404 = old ompxd build";; esac
[ "$F" = 0 ] && echo "all checks passed" || echo "some checks FAILED"
exit $F
