#!/bin/sh
# Build and install ompxd (run as root, or with sudo).
#   JMPX_SRC=/path/to/JMPX  (built; default ~SUDO_USER/src/JMPX)
#   MARCH=core2 for the PowerEdge 860
# Installs: /opt/ompx/{bin,lib} (ompxd, ompxd-run, and the scope bridge),
#   /etc/ompx/ompxd.conf (kept if present), /etc/init.d/ompxd,
#   /etc/logrotate.d/ompxd.
# Set the web UI password with: sudo /opt/ompx/bin/ompxd --set-password
# Does not enable start at boot unless ENABLE=1.
#
# The scope bridge source must be at:
#   $HERE/etc/ompx-scope-bridge.py
#
# The bridge is installed here and started and stopped with ompxd by /etc/init.d/ompxd.
#
# Why it is written this way: it targets Devuan with SysVinit (update-rc.d,
# no systemd units). It builds as the invoking user, not root, so obj/ never
# ends up root-owned and a later `make` as that user works. The binary goes in
# as ompxd.new and is renamed over the old one: an ompxd that is running keeps
# the old file open ("text file busy" otherwise).
# /etc/ompx is group ompx and group-writable because the web UI runs as ompx
# and saves the config there. An existing /etc/ompx/ompxd.conf is never
# overwritten. Build flags: MARCH=core2 for the PowerEdge's Xeon X3220
# (no SSE4.1). POSIX sh (dash): no bashisms.

set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
U=${SUDO_USER:-$(id -un)}
UHOME=$(getent passwd "$U" | cut -d: -f6)
JMPX_SRC=${JMPX_SRC:-$UHOME/src/JMPX}
MARCH=${MARCH:-}

[ "$(id -u)" -eq 0 ] || {
  echo "run as root (sudo $0)"
  exit 1
}

command -v apt-get >/dev/null 2>&1 || {
  echo "apt-get not found; install python3-websockets and alsa-utils manually"
  exit 1
}

[ -f "$JMPX_SRC/build/liblibJMPX.so" ] || {
  echo "libJMPX not built in $JMPX_SRC/build"
  exit 1
}

[ -f "$HERE/etc/ompx-scope-bridge.py" ] || {
  echo "missing bridge source: $HERE/etc/ompx-scope-bridge.py"
  exit 1
}

# Runtime tools: the optional ALSA scope bridge (python3-websockets, alsa-utils) and ffmpeg for the [monitor] listen feed.
DEBIAN_FRONTEND=noninteractive apt-get install -y \
  python3-websockets \
  alsa-utils \
  ffmpeg

for p in libavformat libavcodec libswresample libavutil; do
  pkg-config --exists "$p" || {
    echo "missing $p: sudo apt-get install -y libavformat-dev libavcodec-dev libswresample-dev libavutil-dev"
    exit 1
  }
done

# Build as the invoking user, not root (also repairs an obj/ left root-owned
# by an earlier run).
mkdir -p "$HERE/obj"
chown -R "$U" "$HERE/obj"

EXTRA=""
[ -n "$MARCH" ] && EXTRA="QMAKE_CXXFLAGS+=-march=$MARCH"

(
  cd "$HERE/obj"
  su "$U" -c "qmake JMPX_SRC='$JMPX_SRC' $EXTRA ../ompxd.pro && make -s -j\$(nproc)"
)

id ompx >/dev/null 2>&1 || \
  useradd --system --home-dir /opt/ompx --shell /usr/sbin/nologin ompx

usermod -a -G audio ompx

install -d /opt/ompx/bin /opt/ompx/lib /etc/ompx
install -d -o ompx -g ompx /var/lib/ompx
install -d -o ompx -g ompx /var/lib/ompx/config-history

# An ompxd already running keeps the old binary open: install beside it and
# rename (no "text file busy").
install -m 0755 "$HERE/obj/ompxd" /opt/ompx/bin/ompxd.new
mv -f /opt/ompx/bin/ompxd.new /opt/ompx/bin/ompxd

install -m 0755 "$HERE/etc/ompxd-run" /opt/ompx/bin/ompxd-run
install -m 0755 "$HERE/etc/ompx-scope-bridge.py" \
  /opt/ompx/bin/ompx-scope-bridge

cp -a "$JMPX_SRC"/build/liblibJMPX.so* /opt/ompx/lib/

if grep -q '^\[input\]' /etc/ompx/ompxd.conf 2>/dev/null; then
  # Phase 1 config: keep a copy, install the Phase 2 one.
  mv /etc/ompx/ompxd.conf /etc/ompx/ompxd.conf.phase1
  echo "old Phase 1 config saved as /etc/ompx/ompxd.conf.phase1"
fi

[ -f /etc/ompx/ompxd.conf ] || \
  install -m 0644 "$HERE/etc/ompxd.conf" /etc/ompx/ompxd.conf

# The web UI saves settings and passwords as user ompx: the folder and files
# are group ompx, group-writable.
chgrp ompx /etc/ompx /etc/ompx/ompxd.conf
chmod 0775 /etc/ompx
chmod 0664 /etc/ompx/ompxd.conf

if [ -f /etc/ompx/web.users ]; then
  chgrp ompx /etc/ompx/web.users
  chmod 0660 /etc/ompx/web.users
fi
if [ -f /etc/ompx/web.passwd ]; then
  chgrp ompx /etc/ompx/web.passwd
  chmod 0660 /etc/ompx/web.passwd
fi

install -m 0755 "$HERE/etc/init.d/ompxd" /etc/init.d/ompxd
install -m 0644 "$HERE/etc/logrotate.d/ompxd" /etc/logrotate.d/ompxd

[ "${ENABLE:-0}" = 1 ] && update-rc.d ompxd defaults

/opt/ompx/bin/ompxd -c /etc/ompx/ompxd.conf --check-config

echo "installed. start with: /etc/init.d/ompxd start"
echo "web UI: http://THIS-MACHINE:8080/"
echo "scope bridge installed at /opt/ompx/bin/ompx-scope-bridge"
echo "scope: the engine taps its own composite ([web] scope=tap, the default); the bridge starts only with OMPX_SCOPE_BRIDGE=1 in /etc/default/ompxd"
