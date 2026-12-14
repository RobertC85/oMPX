#!/bin/sh
# rds_e2e.sh: RadioText from a file and a URL, decoded from the composite
# Checks:   PI, PS, RT and the A/B toggle, text hold and fallback, default RT on backup; ends "RDS E2E: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/rds_e2e.sh
#
# Phase 4. No network or sound card needed (a local HTTP server on 127.0.0.1 stands in for AzuraCast).
#  1. file source: RT follows a text file; the composite is decoded (rds_decode.py) to check PI, PS, both RTs and the A/B toggle,
#     including a title with accents and an en dash, which must arrive as plain ASCII
#  2. url source: AzuraCast-style JSON through the {artist} - {title} template, then a change
#  3. url source failing: the last text is held for rt_hold_s, then the default RT returns
#  4. backup on air: the default RT is sent instead of the now-playing text
cd "$(dirname "$0")/.."
D=/tmp/ompx-rds; rm -rf $D; mkdir -p $D/www; FAIL=0; PORT=8765
st() { python3 -c "import json,sys; j=json.load(open('$1'))['rds']; print(j.get('$2'))" 2>/dev/null; }
want() {   # want <label> <status file> <field> <expected>
    got=$(st "$2" "$3")
    if [ "$got" = "$4" ]; then echo "  [ok] $1: $3 = '$got'"; else echo "  [FAIL] $1: $3 = '$got', expected '$4'"; FAIL=1; fi
}
started() {   # wait (up to 30 s) for the first status file, so slow start-ups don't shift the timing
    i=0; while [ ! -s "$1.json" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i+1)); done
}
audio_at() {   # wait until the engine has produced <seconds> of audio (60 ms blocks), however fast the machine is
    while :; do
        b=$(python3 -c "import json; print(json.load(open('$1.json'))['blocks'])" 2>/dev/null || echo 0)
        [ $((b * 60)) -ge $(($2 * 1000)) ] && return; sleep 0.2
    done
}
conf() {   # conf <file> <primary type> <primary url> <rds lines...>
    f=$1; t=$2; u=$3; shift 3
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n[primary]\ntype=%s\nurl=%s\ntimeout_s=2\n' "$f" "$f" "$t" "$u" > $f
    # processing off: RDS doesn't depend on it, and it keeps slow machines (an emulated VM) in real time
    printf '[backup]\ntype=tone\n[failover]\nevent_log=%s.events\nfailback_delay_s=5\n[output]\ntype=%s\npath=%s.wav\n[processing]\nenabled=false\n[rds]\npi=0x5717\nps=TEST PS\nrt=Default text, from the config\nrt_poll_s=1\n' "$f" "${OUT:-null}" "$f" >> $f
    for l in "$@"; do echo "$l" >> $f; done
}

echo "1. file source, decoded from the composite"
printf 'Artist One - Song One\n' > $D/rt.txt
OUT=wav conf $D/c1 tone "" rt_source=file rt_file=$D/rt.txt
obj/ompxd -c $D/c1 & E=$!
started $D/c1; audio_at $D/c1 7; printf 'Caf\303\251 Tacvba \342\200\223 Eres (en vivo)\n' > $D/rt.txt
audio_at $D/c1 16; cp $D/c1.json $D/c1-end.json; kill $E; wait $E 2>/dev/null
echo "  late blocks: $(python3 -c "import json; print(json.load(open('$D/c1-end.json'))['late_blocks'])")"
want "file" $D/c1-end.json rt "Cafe Tacvba - Eres (en vivo)"
want "file" $D/c1-end.json rt_origin file
grep -E "rds:" $D/c1.log | sed 's/^/  log: /'
echo "  decoding the composite (pure Python, about a minute)..."
python3 tests/rds_decode.py $D/c1.wav --expect-pi 0x5717 --expect-ps "TEST PS" --expect-rt "Artist One - Song One" \
    --expect-rt "Cafe Tacvba - Eres (en vivo)" > $D/dec.txt 2>&1 || FAIL=1
sed 's/^/  /' $D/dec.txt
rm -f $D/c1.wav

echo "2. url source (AzuraCast JSON)"
np() { printf '{"station":{"name":"Test"},"now_playing":{"song":{"text":"%s - %s","artist":"%s","title":"%s","album":"A"}},"live":{"is_live":false}}' "$1" "$2" "$1" "$2" > $D/www/np.json; }
np "Artist Two" "Title Two"
( cd $D/www && exec python3 -m http.server $PORT --bind 127.0.0.1 >/dev/null 2>&1 ) & H=$!
sleep 1
conf $D/c2 tone "" rt_source=url rt_url=http://127.0.0.1:$PORT/np.json "rt_format={artist} - {title}" rt_hold_s=3
obj/ompxd -c $D/c2 & E=$!
started $D/c2; sleep 3; cp $D/c2.json $D/c2a.json
want "url" $D/c2a.json rt "Artist Two - Title Two"
want "url" $D/c2a.json rt_origin url
np "Artist Three" "Title, with a comma"; sleep 3; cp $D/c2.json $D/c2b.json
want "url change" $D/c2b.json rt "Artist Three - Title, with a comma"

echo "3. url source failing: hold for rt_hold_s (3 s), then the default"
kill $H; wait $H 2>/dev/null
sleep 2; cp $D/c2.json $D/c2c.json
want "held" $D/c2c.json rt "Artist Three - Title, with a comma"
sleep 5; cp $D/c2.json $D/c2d.json
want "fallback" $D/c2d.json rt "Default text, from the config"
want "fallback" $D/c2d.json rt_origin default
kill $E; wait $E 2>/dev/null
grep -E "rds:" $D/c2.log | sed 's/^/  log: /'

echo "4. backup on air"
np "Artist Four" "Title Four"
( cd $D/www && exec python3 -m http.server $PORT --bind 127.0.0.1 >/dev/null 2>&1 ) & H=$!
sleep 1
conf $D/c4 stream http://127.0.0.1:$PORT/no-such-stream rt_source=url rt_url=http://127.0.0.1:$PORT/np.json
obj/ompxd -c $D/c4 & E=$!
started $D/c4; sleep 4; cp $D/c4.json $D/c4a.json; kill $E; wait $E 2>/dev/null; kill $H; wait $H 2>/dev/null
want "backup" $D/c4a.json rt_origin backup
want "backup" $D/c4a.json rt "Default text, from the config"
want "backup" $D/c4a.json now_playing "Artist Four - Title Four"

[ $FAIL = 0 ] && echo "RDS E2E: PASS" || { echo "RDS E2E: FAIL"; exit 1; }
