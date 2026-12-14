#!/bin/sh
# ps_scroll_check.sh: the dynamic PS (scroll and words), decoded from the composite
# Checks:   every decoded PS is a whole expected frame, in order, most of them seen; ends "PS SCROLL: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/ps_scroll_check.sh
#
# ompxd with ps_mode=scroll and =words on a fixed text, decoded with tests/rds_decode.py.
# Every PS a receiver assembles must be exactly one of the expected 8-character frames (a frame changed mid-cycle
# would show up as a mix of two), the frames must come in order, and most of them must be seen.
cd "$(dirname "$0")/.."
D=/tmp/ompx-ps; rm -rf $D; mkdir -p $D; FAIL=0
. tests/wait_lib.sh
leftovers "ompxd -c /tmp/ompx-ps/"
RT="Digital Underground - Blind Mice"
run() {   # run <name> <mode> <ps_step_s> <seconds of audio> <share of frames that must be seen> [ps_text_default]
    f=$D/$1
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n[primary]\ntype=tone\n[backup]\ntype=silence\n' $f $f > $f
    printf '[failover]\nevent_log=\n[output]\ntype=wav\npath=%s.wav\n[processing]\nenabled=false\n' $f >> $f
    printf '[rds]\npi=0x5717\npty=22\nps=WAXZ\nrt=%s\nrt_source=none\nps_mode=%s\nps_text={ps} {rt}\nps_step_s=%s\nps_hold_s=1\n' "$RT" $2 $3 >> $f
    # with rt_source=none the RT is the default one, so ps_text_default (when given) is what scrolls
    expect="WAXZ $RT"; [ -n "$6" ] && { printf 'ps_text_default=%s\n' "$6" >> $f; expect=$6; }
    obj/ompxd -c $f & E=$!
    engine_wait $f.json $4 $E $f.log; stop_pid $E ompxd
    python3 tests/rds_decode.py $f.wav > $f.txt 2>&1
    python3 - "$2" "$expect" $f.txt "$5" "$1" <<'EOF'
import re, sys
mode, text, out, need, name = sys.argv[1], sys.argv[2], open(sys.argv[3]).read(), float(sys.argv[4]), sys.argv[5]
if mode == 'words':
    words = []
    for w in text.split():
        while len(w) > 8: words.append(w[:8]); w = w[8:]
        words.append(w)
    frames, page = [], ''
    for w in words:
        if page and len(page) + 1 + len(w) > 8: frames.append(page); page = ''
        page = w if not page else page + ' ' + w
    frames.append(page); frames = [(' ' * ((8 - len(p)) // 2) + p).ljust(8) for p in frames]
else:
    last = len(text) - 8; frames = [text[i:i + 8] for i in range(0, last)] + [text[last:]]
got = re.findall(r'^  PS +[\d.]+ s  "(.{8})"$', out, re.M)
print('  %s: %d frames expected, %d PS changes decoded' % (name, len(frames), len(got)))
bad = [g for g in got if g not in frames]
for g in bad: print('    [FAIL] not a frame (mixed?): "%s"' % g)
idx = [frames.index(g) for g in got if g in frames]
back = sum(1 for a, b in zip(idx, idx[1:]) if b < a and b != 0)   # backwards, except starting over
seen = len(set(idx)) / len(frames)
print('    first: %s' % ' | '.join('"%s"' % g for g in got[:6]))
print('    out of order: %d, frames seen %.0f %%' % (back, 100 * seen))
ok = not bad and back == 0 and seen >= need and 'PI 0x5717, PTY 22' in out
print('    [%s] %s: no mixed frames, in order, %.0f %% seen (need %.0f %%)' % ('ok' if ok else 'FAIL', name, 100 * seen, 100 * need)); sys.exit(0 if ok else 1)
EOF
    [ $? = 0 ] || FAIL=1
}
# the defaults (scroll 1 s, words 2 s: each frame on air for about two full PS cycles or more), then scroll at its
# fastest (0.5 s; ompxd then waits for libJMPX's next batch of groups, about 1 s, so no frame is skipped)
run scroll scroll 0 40 0.9; run words words 0 20 0.9; run fast scroll 0.5 40 0.8
# no now-playing text: the station's default PS text instead
run default words 0 20 0.9 "99.9FM Wax Radio Indy .com"
[ $FAIL = 0 ] && echo "PS SCROLL: PASS" || { echo "PS SCROLL: FAIL"; exit 1; }
