#!/bin/sh
# setup_kiosk.sh: put the on-air kiosk page full screen on the PowerEdge's own display
# Checks:   nothing (a set-up tool): prints the new openbox autostart
# Needs:    sudo, the nodm + openbox desktop, chromium or firefox-esr
# Runs on:  PowerEdge                      Goes on air: no
# Usage:    sudo sh tests/setup_kiosk.sh   (env: KIOSK=off to remove, KIOSK_USER, KIOSK_URL)
#
# Shows oMPX's on-air page (http://127.0.0.1:8080/kiosk).
# The desktop there is nodm (automatic login) + openbox; this adds the browser to that user's openbox autostart,
# between "# >>> oMPX kiosk" and "# <<< oMPX kiosk" (run it again to replace it; KIOSK=off removes it).
# The old autostart is kept as autostart.before-kiosk-<date>. Screen blanking is turned off. x11vnc keeps working.
# The desktop user is KIOSK_USER, default NODM_USER from /etc/default/nodm.
# Asks before installing a browser (chromium, about 100 MB) and before restarting the desktop.
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
U=${KIOSK_USER:-$(awk -F= '/^NODM_USER=/ {gsub(/"/, "", $2); print $2}' /etc/default/nodm 2>/dev/null)}
[ -n "$U" ] || { echo "No NODM_USER in /etc/default/nodm: set KIOSK_USER=the desktop user"; exit 1; }
H=$(getent passwd "$U" | cut -d: -f6); [ -d "$H" ] || { echo "No home folder for $U"; exit 1; }
URL=${KIOSK_URL:-http://127.0.0.1:8080/kiosk}
A=$H/.config/openbox/autostart
echo "Kiosk for desktop user $U ($A)"
ask() { printf '%s\n> ' "$1"; read -r ans || ans=n; echo "A: $ans"; case "$ans" in y|Y|yes) return 0 ;; esac; return 1; }

B=
if [ "${KIOSK:-on}" != off ]; then
    for b in chromium chromium-browser firefox-esr firefox; do command -v $b > /dev/null && { B=$b; break; }; done
    if [ -z "$B" ]; then
        echo "No browser is installed (chromium or firefox-esr)."
        ask "Install chromium now with apt-get (about 100 MB download)? (y/n)" || { echo "Kiosk not set up."; exit 0; }
        apt-get install -y chromium > /tmp/kiosk-apt.log 2>&1 || { echo "apt-get failed:"; tail -n 5 /tmp/kiosk-apt.log; exit 1; }
        B=chromium
    fi
    echo "Browser: $B ($($B --version 2>/dev/null | head -n 1))"
fi

install -d -o "$U" -g "$(id -gn "$U")" "$H/.config/openbox"
[ -f "$A" ] && cp -p "$A" "$A.before-kiosk-$(date +%Y%m%d-%H%M%S)"
[ -f "$A" ] && sed '/^# >>> oMPX kiosk/,/^# <<< oMPX kiosk/d' "$A" > "$A.tmp" || : > "$A.tmp"
if [ -n "$B" ]; then
    case $B in
        chromium*) RUN="$B --kiosk --noerrdialogs --disable-infobars --disable-session-crashed-bubble --no-first-run --disable-translate --check-for-update-interval=31536000 --password-store=basic --user-data-dir=\$HOME/.cache/ompx-kiosk $URL" ;;
        *)         RUN="$B --kiosk --profile \$HOME/.cache/ompx-kiosk-ff $URL"; mkdir -p "$H/.cache/ompx-kiosk-ff"; chown "$U" "$H/.cache/ompx-kiosk-ff" ;;
    esac
    cat >> "$A.tmp" <<EOF
# >>> oMPX kiosk (tests/setup_kiosk.sh, $(date +%Y-%m-%d)): the on-air page full screen; started again if closed
xset s off -dpms s noblank 2>/dev/null
(sleep 8; while :; do $RUN > /dev/null 2>&1; sleep 5; done) &
# <<< oMPX kiosk
EOF
fi
mv "$A.tmp" "$A"; chown "$U" "$A"; chmod 0755 "$A"
echo "openbox autostart of $U now:"; sed 's/^/  /' "$A"
others=$(grep -v '^#' "$A" | grep -v '^$' | grep -viE 'xset|ompx-kiosk|while :' )
[ -n "$others" ] && echo "Other things it starts (check that nothing of the old chain, e.g. Stereo Tool or mplayer, is left):" && echo "$others" | sed 's/^/  /'
if [ -x /etc/init.d/nodm ] && ask "Restart the desktop now so it takes effect? (the screen and any VNC session reconnect; oMPX keeps running) (y/n)"; then
    /etc/init.d/nodm restart; echo "Desktop restarted. The kiosk page appears in about 10 s."
else echo "It takes effect at the next desktop start (reboot, or: sudo /etc/init.d/nodm restart)."; fi
