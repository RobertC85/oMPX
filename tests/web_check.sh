#!/bin/sh
# web_check.sh: the web API, logins, manual source selection, config saving and the supervisor
# Checks:   one PASS/FAIL line per check, ends "web check: all PASS" (exit 1 if any failed)
# Needs:    built obj/ompxd, python3, curl; ports 18080 and 18001 free
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/web_check.sh   (env: PORT=18080)
#
# Phase 6. ompxd runs under tests' copy of etc/ompxd-run with a local tone stream as primary and a 400 Hz tone as backup,
# output null.
cd "$(dirname "$0")/.." || exit 1
PORT=${PORT:-18080}; T=/tmp/webchk; rm -rf $T; mkdir -p $T
B=http://127.0.0.1:$PORT; FAILS=0
ok() { echo "PASS $*"; }; bad() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
J() { python3 -c "import json,sys; j=json.load(sys.stdin); print($1)"; }

# a tone stream as the primary (tests/tone_stream.py serves an endless WAV stream over HTTP)
python3 tests/tone_stream.py 18001 --clock $T/status.json > $T/stream.log 2>&1 & STR=$!
cat > $T/ompxd.conf <<EOF
[engine]
rt_priority=0
lock_memory=false
status_file=$T/status.json
log_file=$T/ompxd.log
[primary]
type=stream
url=http://127.0.0.1:18001/tone
buffer_ms=1500
[backup]
type=tone
tone_left_hz=400
tone_right_hz=400
[failover]
failback_delay_s=5
event_log=$T/events.log
[output]
type=null
[rds]
ps=WAXZ
ps_mode=scroll
ps_text=99.9FM Wax Radio Indy .com
rt_source=none
[web]
listen=127.0.0.1
port=$PORT
password_file=$T/web.passwd
kiosk_from=10.9.9.9
EOF
printf 'secret-pass-1\n' | obj/ompxd -c $T/ompxd.conf --set-password > $T/setpw.out 2>&1
check "set-password writes the hash file" "grep -q '^ompx-sha256\\\$20000\\\$' $T/web.passwd && ! grep -q secret $T/web.passwd"
printf 'short\n' | obj/ompxd -c $T/ompxd.conf --set-password > /dev/null 2>&1; check "a short password is refused" "[ \$? -ne 0 ]"

OMPXD=$PWD/obj/ompxd OMPX_SUPERVISOR_LOG=$T/supervisor.log sh etc/ompxd-run $T/ompxd.conf & SUP=$!
i=0; while ! curl -s $B/api/session > /dev/null 2>&1 && [ $i -lt 100 ]; do sleep 0.3; i=$((i + 1)); done
check "web server answers" "curl -s $B/api/session | grep -q logged_in"
check "UI page served" "curl -s $B/ | grep -q '<title>oMPX</title>'"
check "status needs a login (not a kiosk address)" "[ \$(curl -s -o /dev/null -w '%{http_code}' $B/api/status) = 401 ]"
check "kiosk page needs a login from here" "[ \$(curl -s -o /dev/null -w '%{http_code}' $B/kiosk) = 403 ]"
check "POST without X-OMPX refused" "[ \$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{\"password\":\"secret-pass-1\"}' $B/api/login) = 403 ]"
check "wrong password refused" "curl -s -X POST -H 'X-OMPX: 1' -d '{\"password\":\"nope\"}' $B/api/login | grep -q 'wrong user name or password'"
C="-b $T/cj -c $T/cj"
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"password":"secret-pass-1"}' $B/api/login > $T/login.json
check "login" "grep -q '\"ok\":true' $T/login.json && grep -q ompx_session $T/cj"
check "cookie is HttpOnly + SameSite=Strict" "curl -s -D - -o /dev/null -X POST -H 'X-OMPX: 1' -d '{\"password\":\"secret-pass-1\"}' $B/api/login | grep -qi 'HttpOnly; SameSite=Strict'"
sleep 6
curl -s $C $B/api/status > $T/s1.json
check "status: running on the primary, mode auto" "[ \"\$(J \"j['state'],j['active_source'],j['mode']\" < $T/s1.json)\" = 'running primary auto' ]"
check "status: PS scrolls the station name" "J \"j['rds']['ps_text']\" < $T/s1.json | grep -q '99.9FM Wax'"

# manual selection
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"path":"main","mode":"backup"}' $B/api/source > /dev/null; sleep 2
check "hold backup: on the backup at once" "[ \"\$(curl -s $C $B/api/status | J \"j['active_source'],j['mode']\")\" = 'backup backup' ]"
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"path":"main","mode":"auto"}' $B/api/source > /dev/null; sleep 2
check "back to automatic: primary healthy, back at once" "[ \"\$(curl -s $C $B/api/status | J \"j['active_source'],j['mode']\")\" = 'primary auto' ]"
check "manual changes are in the event log" "grep -c '\"event\":\"manual\"' $T/events.log | grep -q 2"
check "bad mode refused" "curl -s $C -X POST -H 'X-OMPX: 1' -d '{\"path\":\"main\",\"mode\":\"x\"}' $B/api/source | grep -q error"
check "sca not enabled refused" "curl -s $C -X POST -H 'X-OMPX: 1' -d '{\"path\":\"sca\",\"mode\":\"backup\"}' $B/api/source | grep -q 'not enabled'"
# hold the primary while it fails: it stays on air (dead air), auto would have failed over
# (waits on the engine's state, not fixed times: in the VM the engine runs slower than real time, and the stream's
# buffer of several seconds takes correspondingly long to run dry)
waitst() {   # waitst <python expression on j> <wanted value> <max seconds>: 0 when reached
    n=0; while [ $n -lt $(($3 * 2)) ]; do [ "$(curl -s $C $B/api/status | J "$1" 2>/dev/null)" = "$2" ] && return 0; sleep 0.5; n=$((n + 1)); done; return 1
}
kill $STR
check "automatic: fails over when the stream stops" "waitst \"j['active_source']\" backup 90"
python3 tests/tone_stream.py 18001 --clock $T/status.json > $T/stream.log 2>&1 & STR=$!
check "automatic: fails back when it is healthy again" "waitst \"j['active_source']\" primary 90"
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"path":"main","mode":"primary"}' $B/api/source > /dev/null; sleep 1
kill $STR
waitst "j['primary']['state'] != 'playing'" True 90
sleep 3
check "hold primary: stays on the primary although it stopped (dead air)" "[ \"\$(curl -s $C $B/api/status | J \"j['active_source'],j['mode']\")\" = 'primary primary' ]"
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"path":"main","mode":"auto"}' $B/api/source > /dev/null
check "automatic again: fails over at once" "waitst \"j['active_source']\" backup 4"
python3 tests/tone_stream.py 18001 --clock $T/status.json > $T/stream.log 2>&1 & STR=$!
waitst "j['active_source']" primary 90

# logs
check "events tail" "curl -s $C '$B/api/events?lines=5' | grep -q '\"event\"'"
check "engine log tail" "curl -s $C '$B/api/log?lines=5' | grep -qE 'INFO|WARN'"

# config: a bad one is refused and changes nothing; a good one is saved, a copy kept, and ompxd restarts
curl -s $C $B/api/config > $T/cfg.txt
check "config text served" "grep -q '^\[web\]' $T/cfg.txt"
sed 's/^ps=WAXZ$/ps=TOOLONGNAME/' $T/cfg.txt > $T/bad.txt
curl -s $C -X POST -H 'X-OMPX: 1' -H 'Content-Type: text/plain' --data-binary @$T/bad.txt $B/api/config > $T/bad.json
check "bad config refused with the reason" "grep -q 'at most 8 characters' $T/bad.json && cmp -s $T/cfg.txt $T/ompxd.conf"
pid1=$(J "j['pid']" < $T/s1.json)
sed 's/^ps_text=.*$/ps_text=WAXZ TEST TEXT/' $T/cfg.txt > $T/good.txt
curl -s $C -X POST -H 'X-OMPX: 1' -H 'Content-Type: text/plain' --data-binary @$T/good.txt $B/api/config > $T/good.json
check "good config saved" "grep -q '\"restarting\":true' $T/good.json && grep -q '^ps_text=WAXZ TEST TEXT' $T/ompxd.conf"
check "previous config kept" "ls $T/ompxd.conf.2* /var/lib/ompx/config-history/ompxd.conf.2* 2>/dev/null | grep -q ."
i=0; while [ $i -lt 60 ]; do sleep 0.5; i=$((i + 1)); p=$(curl -s $C $B/api/status 2>/dev/null | J "j['pid']" 2>/dev/null); [ -n "$p" ] && [ "$p" != "$pid1" ] && break; done
check "ompxd restarted by the supervisor (pid $pid1 -> $p)" "[ -n \"$p\" ] && [ \"$p\" != \"$pid1\" ]"
check "the login survived the restart" "[ \$(curl -s $C -o /dev/null -w '%{http_code}' $B/api/status) = 200 ]"
sleep 2
check "the new PS text is on air" "curl -s $C $B/api/status | J \"j['rds']['ps_text']\" | grep -q 'WAXZ TEST TEXT'"

# crash: the supervisor starts it again
p2=$(curl -s $C $B/api/status | J "j['pid']"); kill -KILL "$p2"
i=0; while [ $i -lt 40 ]; do sleep 0.5; i=$((i + 1)); p3=$(curl -s $C $B/api/status 2>/dev/null | J "j['pid']" 2>/dev/null); [ -n "$p3" ] && [ "$p3" != "$p2" ] && break; done
check "after a crash ompxd is back ($p2 -> $p3, ${i}x0.5 s)" "[ -n \"$p3\" ] && [ \"$p3\" != \"$p2\" ]"
check "supervisor log notes it" "grep -q 'exited with code' $T/supervisor.log"

# password change, logout
check "password change needs the current one" "curl -s $C -X POST -H 'X-OMPX: 1' -d '{\"current\":\"x\",\"new\":\"new-pass-123\"}' $B/api/password | grep -q wrong"
curl -s $C -X POST -H 'X-OMPX: 1' -d '{"current":"secret-pass-1","new":"new-pass-123"}' $B/api/password > /dev/null
check "password changed logs everyone out" "[ \$(curl -s $C -o /dev/null -w '%{http_code}' $B/api/status) = 401 ]"
check "new password works" "curl -s -X POST -H 'X-OMPX: 1' -d '{\"password\":\"new-pass-123\"}' $B/api/login | grep -q '\"ok\":true'"
for n in 1 2 3 4 5; do curl -s -X POST -H 'X-OMPX: 1' -d '{"password":"bad"}' $B/api/login > /dev/null; done
check "five wrong passwords lock the address" "curl -s -X POST -H 'X-OMPX: 1' -d '{\"password\":\"new-pass-123\"}' $B/api/login | grep -q 'too many'"

# stop: TERM to the supervisor stops ompxd too
kill -TERM $SUP; sleep 3
check "stopping the supervisor stops ompxd" "! pgrep -f '$T/ompxd.conf' > /dev/null"
kill $STR 2>/dev/null
echo; tail -n 6 $T/supervisor.log
[ $FAILS -eq 0 ] && { echo "web check: all PASS"; exit 0; } || { echo "web check: $FAILS FAILED"; exit 1; }
