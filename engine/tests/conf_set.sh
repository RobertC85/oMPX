#!/bin/sh
# conf_set.sh: print a copy of an ompxd.conf with some keys changed or added
# Checks:   nothing (a helper for other tests and go_live.sh)
# Needs:    awk
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/conf_set.sh etc/ompxd.conf agc/target_dbfs=-16 "multiband/crossover_hz=150 4000" > /tmp/x.conf
#
# One argument per key; values may contain spaces but not |.
f=$1; shift
awk -v sets="$(printf '%s|' "$@")" '
    BEGIN { n = split(sets, a, "|"); n--; for (i = 1; i <= n; i++) { k = substr(a[i], 1, index(a[i], "=") - 1); v[k] = substr(a[i], index(a[i], "=") + 1); seen[k] = 0 } }
    function flush(   k, s) { for (k in v) { s = substr(k, 1, index(k, "/") - 1); if (s == sec && !seen[k]) { print substr(k, index(k, "/") + 1) "=" v[k]; seen[k] = 1 } } }
    /^\[/ { flush(); sec = substr($0, 2, index($0, "]") - 2); print; next }
    /^[a-z_0-9]+[ ]*=/ { k = sec "/" substr($0, 1, index($0, "=") - 1); sub(/ +$/, "", k); if (k in v) { print substr(k, index(k, "/") + 1) "=" v[k]; seen[k] = 1; next } }
    { print }
    END { flush(); for (k in v) if (!seen[k]) ns[substr(k, 1, index(k, "/") - 1)] = 1
          for (s in ns) { print "[" s "]"; for (k in v) if (!seen[k] && substr(k, 1, index(k, "/") - 1) == s) print substr(k, index(k, "/") + 1) "=" v[k] } }' "$f"
