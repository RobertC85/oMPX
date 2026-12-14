#!/bin/sh
# service_check.sh: the INSTALLED service: install, init script, web save, crash restart, stop
# Checks:   every line PASS, ends "service check: all PASS"
# Needs:    passwordless sudo, curl, python3, libJMPX in ~/src/JMPX; REPLACES /etc/ompx/ompxd.conf and web.passwd
# Runs on:  VM only                        Goes on air: no
# Usage:    sh tests/service_check.sh
#
# Phase 6. It installs to /opt/ompx and replaces /etc/ompx/ompxd.conf with the shipped config, output null and a
# silent backup, as the VM has no Juli@.
cd "$(dirname "$0")/.." || exit 1
FAILS=0; ok() { echo "PASS $*"; }; bad() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
J() { python3 -c "import json,sys; j=json.load(sys.stdin); print($1)"; }
B=http://127.0.0.1:8080; C="-b /tmp/svcchk.cj -c /tmp/svcchk.cj"; rm -f /tmp/svcchk.cj

sudo /etc/init.d/ompxd stop > /dev/null 2>&1
sudo JMPX_SRC=$HOME/src/JMPX ENABLE=1 sh install.sh > /tmp/svcchk-install.log 2>&1; check "install.sh" "[ $? -eq 0 ]"
check "supervisor installed" "[ -x /opt/ompx/bin/ompxd-run ]"
check "boot links" "ls /etc/rc2.d | grep -q ompxd"
sh tests/conf_set.sh etc/ompxd.conf output/type=null backup/type=silence > /tmp/svcchk.conf
sudo install -m 0664 -o root -g ompx /tmp/svcchk.conf /etc/ompx/ompxd.conf
PW=$(head -c 12 /dev/urandom | base64 | tr -d '/+=')   # never printed
printf '%s\n' "$PW" | sudo /opt/ompx/bin/ompxd --set-password > /dev/null && sudo chgrp ompx /etc/ompx/web.passwd && sudo chmod 0660 /etc/ompx/web.passwd
check "/etc/ompx group-writable for the service user" "[ \"\$(stat -c '%G %a' /etc/ompx)\" = 'ompx 775' ] && [ \"\$(stat -c '%G %a' /etc/ompx/ompxd.conf)\" = 'ompx 664' ]"

sudo /etc/init.d/ompxd start > /dev/null 2>&1
i=0; while ! curl -s $B/api/session > /dev/null 2>&1 && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
check "service started, web UI answers" "curl -s $B/api/session | grep -q password_set"
check "status: init script shows running" "/etc/init.d/ompxd status 2>&1 | head -n 1 | grep -q 'is running'"
check "ompxd runs as ompx under ompxd-run" "ps -o user= -p \$(pgrep -x ompxd) | grep -q ompx && pgrep -f ompxd-run > /dev/null"
check "kiosk page from this machine without login" "[ \$(curl -s -o /dev/null -w '%{http_code}' $B/kiosk) = 200 ]"
curl -s $C -X POST -H 'X-OMPX: 1' -d "{\"password\":\"$PW\"}" $B/api/login > /dev/null
sleep 5
curl -s $C $B/api/status > /tmp/svcchk-s.json
check "status via the UI: running" "[ \"\$(J \"j['state']\" < /tmp/svcchk-s.json)\" = running ]"
check "real-time scheduling under the init script" "[ \"\$(J \"j['realtime_sched']\" < /tmp/svcchk-s.json)\" = True ]"
pid1=$(J "j['pid']" < /tmp/svcchk-s.json)
curl -s $C $B/api/config | sed 's/^ps_text=.*$/ps_text=99.9FM Wax Radio Indy .com SERVICE TEST/' > /tmp/svcchk-new.conf
curl -s $C -X POST -H 'X-OMPX: 1' -H 'Content-Type: text/plain' --data-binary @/tmp/svcchk-new.conf $B/api/config > /tmp/svcchk-save.json
check "save from the UI as the service user" "grep -q restarting /tmp/svcchk-save.json && grep -q 'SERVICE TEST' /etc/ompx/ompxd.conf"
check "old config kept in /var/lib/ompx/config-history" "ls /var/lib/ompx/config-history | grep -q 'ompxd.conf.2'"
i=0; while [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); p=$(curl -s $C $B/api/status 2>/dev/null | J "j['pid']" 2>/dev/null); [ -n "$p" ] && [ "$p" != "$pid1" ] && break; done
check "restarted with the new config ($pid1 -> $p, ${i} s)" "[ -n \"$p\" ] && [ \"$p\" != \"$pid1\" ] && curl -s $C $B/api/status | grep -q 'SERVICE TEST'"
sudo kill -KILL "$p"
i=0; while [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); q=$(curl -s $C $B/api/status 2>/dev/null | J "j['pid']" 2>/dev/null); [ -n "$q" ] && [ "$q" != "$p" ] && break; done
check "after a crash back in ${i} s ($p -> $q)" "[ -n \"$q\" ] && [ \"$q\" != \"$p\" ]"
sudo /etc/init.d/ompxd stop > /dev/null 2>&1; sleep 1
check "stop stops both ompxd and the supervisor" "! pgrep -x ompxd > /dev/null && ! pgrep -f ompxd-run > /dev/null"
echo; sudo tail -n 5 /var/log/ompx/supervisor.log
[ $FAILS -eq 0 ] && echo "service check: all PASS" || echo "service check: $FAILS FAILED"
