# ompxd: the oMPX FM broadcast processor and MPX generator

`ompxd` (version `0.6.6`) is a headless daemon for an FM station. It takes program audio (an Icecast stream, a
sound card or files), processes it, and writes a 192 kHz composite (stereo + RDS, optionally analog SCA and DSCA) to a
sound card that feeds the exciter. It fails over to a backup source by itself, has a web UI and a kiosk page, and runs
under SysVinit on Devuan. The MPX/RDS/DSCA DSP is JMPX's `libJMPX` (MIT).

## Signal flow

```
 primary: stream | alsa | tone ──┐                 processing: HPF, AGC, EQ, multiband, drive,
                                 ├─ failover ────► pre-emphasis, clipper, 16 kHz FIR, limiter
 backup:  alsa | stream | files ─┘  (crossfade)                      │
                                                                     ▼
 SCA  primary/backup ─ failover ─► ompxd FM modulator, 67 kHz ──►  libJMPX: stereo, pilot, RDS ──► composite ──► null | wav | ALSA
 DSCA primary/backup ─ failover ─► Opus ─► OQPSK, 80 kHz ──────►   (+ SCA, + DSCA)                 (60 ms blocks)

 audio thread: SCHED_FIFO, one block per 60 ms      decoder threads: one per stream (FFmpeg → ring buffer)
 main thread:  RDS text, status.json (1 s), event log, web UI :8080, signals
 process tree: /etc/init.d/ompxd → ompxd-run (restarts it) → ompxd
```

## Build and install (Devuan)

```sh
sudo apt-get install -y build-essential git pkg-config python3 ffmpeg curl qtbase5-dev qtmultimedia5-dev libqt5svg5-dev \
  libopus-dev libasound2-dev librtaudio-dev libfftw3-dev libjack-jackd2-dev \
  libavformat-dev libavcodec-dev libswresample-dev libavutil-dev

# libJMPX, once: only this repository and this commit (look-alike forks exist); the build folder must not be "build"
git clone https://github.com/jontio/JMPX.git ~/src/JMPX && cd ~/src/JMPX && git checkout c8a3c5f
mkdir -p obj && cd obj && qmake ../JMPX.pro && make -j2

# ompxd, from this engine/ folder (MARCH=core2 / -march=core2 for the PowerEdge 860: its Xeon has no SSE4.1)
mkdir -p obj && cd obj && qmake JMPX_SRC=$HOME/src/JMPX "QMAKE_CXXFLAGS+=-march=core2" ../ompxd.pro && make -j2
./ompxd --version

# install as a service, from engine/ (builds if needed; ENABLE=1 also starts it at boot)
sudo JMPX_SRC=$HOME/src/JMPX MARCH=core2 ENABLE=1 sh install.sh
sudo /opt/ompx/bin/ompxd --set-password          # the web UI login
sudo /etc/init.d/ompxd start                     # also: stop | restart | reload | status
```

An existing `/etc/ompx/ompxd.conf` is never overwritten. Every key is documented in [etc/ompxd.conf](etc/ompxd.conf).
The shipped config writes to `type=null`: nothing goes on air until `[output] type=alsa`. To put a station on air for
the first time, use `tests/first_air.sh` (sets the level), then `tests/go_live.sh`.

## Command line

| Flag | Does |
|---|---|
| `-c FILE` | config file (default `/etc/ompx/ompxd.conf`) |
| `-f` | also log to stderr (it always stays in the foreground) |
| `--check-config` | validate the config and exit; the init script runs this before every start |
| `--bench N` | process N seconds of audio as fast as possible and print the real-time factor (no output, no network) |
| `--siggen` | transmitter set-up signals to `[output]`, commands on stdin: `off pilot mono left right tone gain pilotlevel status quit` |
| `--set-password` | set the web UI password (asks twice, or reads one line from a pipe) |
| `--version` | print the version |

Exit codes: 0 = stopped or restart requested, 1 = failed, 2 = usage or config error. `SIGHUP` reopens the log files.

## Where things live on the box

| Path | What |
|---|---|
| `/opt/ompx/bin/`, `/opt/ompx/lib/` | `ompxd`, the supervisor `ompxd-run`, `liblibJMPX.so` |
| `/etc/ompx/` | `ompxd.conf`, `web.passwd` (group `ompx`, writable so the web UI can save) |
| `/var/lib/ompx/` | `config-history/` (last 50 configs), the files backup's position |
| `/var/log/ompx/` | `ompxd.log`, `events.log` (one JSON object per line), `supervisor.log`; rotated weekly |
| `/run/ompx/` | `status.json`, `ompxd-run.pid`, web sessions (gone after a reboot) |
| `/etc/init.d/ompxd`, `/etc/logrotate.d/ompxd` | SysV service, log rotation |

Web UI: `http://THIS-MACHINE:8080/` (plain HTTP, for the station LAN). Kiosk page: `/kiosk`.

## Status (`/run/ompx/status.json`, also `/api/status`)

| Field | Meaning |
|---|---|
| `state` | `starting`, `running`, `stalled` (no audio block for 2 s), `stopping`, `failed` |
| `active_source`, `mode`, `switches`, `last_switch_reason` | which source is on air, automatic or held, and why it last changed |
| `primary` | object: `source`, `level_dbfs`, `healthy_for_s`; for a stream also `state`, `connection`, `buffer_s`, `title`, `reconnects`, `underruns` |
| `backup` | object: `source`, `xruns` (ALSA capture overruns); stream fields as above; for files `file`, `file_index`, `files`, `paused` |
| `output`, `output_xruns`, `output_gain_db` | the sink, its ALSA underruns (recovered by themselves) and the composite trim |
| `composite_peak`, `composite_overs` | peak composite level; samples above full scale (expected 0) |
| `dsp_load_avg`, `late_blocks`, `realtime_sched` | share of one core, blocks slower than real time, whether SCHED_FIFO was granted |
| `processing`, `rds`, `sca`, `dsca` | one object per part (meters, text on air, service sources) |

## Tests

Run from `engine/` with `obj/ompxd` built. Every file in `tests/` starts with what it checks, what it needs, where it
runs, whether it goes on air, and the exact command.

```sh
obj/ompxd -c etc/ompxd.conf --check-config
g++ -O2 -std=c++14 -Isrc tests/failover_sim.cpp -o /tmp/failover_sim && /tmp/failover_sim
MARCH=core2 sh tests/proc_test.sh                                       # processing chain
sh tests/proc_e2e.sh && sh tests/rds_e2e.sh && sh tests/ps_scroll_check.sh
sh tests/services_e2e.sh && sh tests/sca_preemph_check.sh && sh tests/spectrum_e2e.sh
sh tests/backup_e2e.sh && sh tests/web_check.sh && sh tests/siggen_check.sh
sh tests/phase5_report.sh                                               # PowerEdge: the main checks into one report file
```

`first_air.sh` and `go_live.sh` **go on air**. `service_check.sh` replaces the installed config (test VM only). On a
loaded emulated VM `backup_e2e.sh`, `rds_e2e.sh`, `ps_scroll_check.sh` and `decode_rate.sh` can fail on timing: run
them again before suspecting a change.

## More

- [TECHSPEC.md](../TECHSPEC.md): how it works and why. Read it before changing DSP, threads or the init scripts.
- [CLAUDE.md](../CLAUDE.md): the rules for changing anything (LF only, real-time path, SysV, file ownership).
- [docs/history.md](../docs/history.md): what each phase added and every measured result.

## Scope and FFT (kiosk page and Scope tab)

`/kiosk` and the main page's **Scope** tab show the composite as an oscilloscope and a 0-96 kHz FFT (pilot and RDS marked).
By default (`[web] scope=tap`) ompxd copies the composite it has just sent to the output and serves it itself on
`/api/scope`: no sound-card input, loopback cable or extra process is needed, and the scope shows what actually goes to the
transmitter (after gain). Timebases run from 1 ms to **15 s**. Up to 20 ms the scope draws the actual waveform (triggered on a rising zero crossing).
From 50 ms up it draws a **peak envelope** (min and max of every millisecond, kept by the engine for 32 s), so a 5 to 15 s
view shows level changes, dropouts and over-modulation as they happen, scrolling right to left. Long timebases need
`scope=tap`; with the old bridge they are hidden. The browser remembers the timebase.

Both panels are interactive: **move the mouse over a trace** for a readout (time and level, or frequency and dBFS),
**Freeze** holds the display, **Peak hold** keeps the highest level of each frequency (**Clear** resets it). The **Decay** field sets how fast
the held peaks fall, in dB per second: 0 holds them until Clear, 0.75 is the default, 6 to 20 gives a slow-release peak meter. It
is time-based (not tied to the frame rate), paused while the display is frozen, and remembered by the browser.

The panels say why there is no data.

`scope=bridge` is the older way: `etc/ompx-scope-bridge.py` captures a sound-card **input** that carries the composite. It
only works on an input nothing else uses (`[backup] type=alsa` already holds the Juli@'s, which is the "device or resource
busy" error), and it starts only with `export OMPX_SCOPE_BRIDGE=1` in `/etc/default/ompxd`. `scope=off` turns the scope off.

## Kiosk display with a KVM

`/kiosk` is interactive. Move the mouse or press a key and a toolbar appears (it hides after 8 s). **Double-click a panel**
(or press its Enlarge button) to fill the screen with the scope or the FFT, **Esc** goes back. Keys: **Space** freezes,
**H** toggles peak hold, **+** and **-** change the timebase. **Control panel** opens the full web UI in the same
browser (`/?from=kiosk`): log in there with the keyboard to switch source, start tones, listen or change the config.
Control needs a login even on the kiosk, because the kiosk page itself is open to the station's own display. After 10 minutes
without input a control panel opened from the kiosk logs out and returns to the kiosk display. The main page has a
**Kiosk display** link to go back sooner. Chromium in `--kiosk` mode has no address bar, which is why these links exist.

## Exciter feed: stop and resume

**Status tab, Exciter feed.** **Stop feed** fades the composite of one exciter output to silence over 50 ms; **Resume feed**
brings it back the same way. Only that output is affected: the engine, this page, the scope, the listen feed, the meters and the
other output keep running. Outputs: **main** (left channel, always) and **second** (right channel, present when
`[output] right_channel=mpx` feeds a second exciter). A stopped output carries no audio, pilot or RDS, so the exciter is left
unmodulated: stop it on purpose. Admins only; every page and the kiosk show an amber "FEED STOPPED" banner, and stop/resume are
logged with who did it (log and event log: `feed_stop`, `feed_resume`). **The state is not remembered:** after an engine restart
every output is live again, so a watchdog restart can never leave the station silent. The scope shows what is really being sent.
A calibration tone is applied before the gate, so stopping a feed mutes a running tone too.

## Configurations, import/export and diagnostics

**Config tab.** The editor shows an **unsaved changes** marker (also on the tab, and the browser warns before you leave the page).
Under it, **Saved configurations** keeps named copies in `/etc/ompx/configs/` (checked before they are stored): load one into the
editor, duplicate it, export it or delete it; the one equal to the active config is marked ACTIVE. Loading never goes on air by
itself: it only does when you press **Check, save and restart**. **Export** downloads the editor's text (with passwords removed if
you leave the box ticked) and **Import** puts a file into the editor without saving it. **Download diagnostics** gives one
text file for bug reports (versions, system, sound cards, the config with passwords removed, status, the last events and log
lines; it reads files only and starts no process). The log lines contain host names and addresses: read them before posting.

## Metadata and RadioText Plus (RT+)

The now-playing text (AzuraCast JSON, a file, a URL or the stream's own title) is split into **artist** and **title**. Plain text
`Artist - Title` is split at the first separator that has a space on each side, so `AC-DC - Back In Black` stays whole. Rules in
`[rds]`: `parse_separator`, `parse_order` (`artist_title` or `title_artist`), `parse_regex` (named groups `(?<artist>...)`
`(?<title>...)`) and `non_music_regex`. **Backslashes are written twice in the config file** (`\\s`), or use `[[:space:]]`; the
config check catches the common mistake. **Status tab, RDS card, "Try the artist / title parsing"** shows the result of any text
before you commit to a rule, including the RadioText it gives and the RT+ tags, and prints the config lines to keep it.

The RDS card shows the artist, the title and any problem found: **artist or title missing**, **no separator found**, **regex did
not match**, **unreadable characters**, **too long** (RadioText is cut at 64 characters at a word boundary), **non-music**
(matches `non_music_regex`: the default RadioText is shown and RT+ is told "no item") and **stale** (the text has not changed for
`stale_minutes` while the source answers: a stuck feed). With no now-playing text at all, or on the backup input, the default
`rt` is shown. 

**RT+** (`[rds] rt_plus=true`) also tells receivers where the artist and the title are in the RadioText, so they can show them
in separate fields. It needs two RDS group types libJMPX does not have (3A, the announcement, and 11A, the tags), added by
`patches/libJMPX-rtplus.patch` (applies to the pinned commit `c8a3c5f`). ompxd builds and runs with or without it; without it
`rt_plus` is ignored and a warning is logged at start.

```sh
cd ~/src/JMPX && git apply /path/to/engine/patches/libJMPX-rtplus.patch    # once
# rebuild libJMPX as before, then rebuild ompxd and run install.sh
JMPX_SRC=$HOME/src/JMPX sh tests/unit_tests.sh                                   # checks the RT+ group encoding too
```

Verified without a receiver: every group has valid checkwords and is decoded back the way redsea decodes RT+ (content types
item.artist 4 and item.title 1, start and length markers); 3A is about 3 % of the groups and 11A about 10 % (roughly one a second),
and nothing changes when RT+ is off. Not verified: on-air behaviour with real receivers, so check one with RT+ support before relying
on it.

## Optional support note

`[web] donate_url` shows one quiet line in the Account tab inviting support for the project. Nothing is shown while it is empty,
nothing pops up and nothing is ever locked behind a payment.

## Calibration tones (Tones tab, admins only)

The **Tones** tab puts a sine or square wave on air to calibrate the transmitter. **A tone replaces the programme**: it
fades in and out over 50 ms, always stops by itself (the time you set, at most `[testtone] max_minutes`), and every page
shows a red "TEST TONE ON AIR" banner while it runs. Starting and stopping are logged, with who did it, in the log and event log.

- **Audio tone**: 20 Hz to 15 kHz, as programme after the processor and before the stereo encoder, so it goes through the
  encoder with pilot and RDS. Level is % of 100 % audio modulation. Left, right or both.
- **Composite tone**: replaces the composite itself, 1 Hz to about 90 kHz, no pilot or RDS. Level is % of digital full scale.
  Use it to set the transmitter's input level against full scale. The scope and FFT show it.
- **Bessel null**: a composite sine at the frequency where the carrier vanishes. For a sine of frequency f the carrier
  amplitude is J0(deviation / f), which is zero at deviation / f = 2.405, 5.520, 8.654, 11.792, 14.931. Pick the
  deviation at full scale (75 kHz or 50 kHz or your own), the level and the null: the page gives f (1st null at 75 kHz and
  100 %: 31.187 kHz). Adjust the transmitter's input level (or `[output] gain_db`) until the carrier null shows on a
  spectrum analyser or modulation monitor: the peak deviation is then exactly 75 kHz at digital full scale. A higher
  null needs a lower, easier to reach frequency (the 3rd is 8.667 kHz) but is harder to find precisely.
- **Waveform**: sine, square (band-limited, odd harmonics only), **sweep** (a repeating logarithmic sine sweep between two
  frequencies: broad frequency response; the banner shows where it is) and **two-tone** (two sines at a chosen amplitude ratio:
  SMPTE 60 Hz + 7 kHz at 4:1, CCIF 14 + 15 kHz at 1:1; scaled so the sum peaks at the level).
- **Levels start low** (10 %; the Bessel helper starts at 25 %): raise them on purpose. Each kind has an "about" panel in the page
  with its purpose, limits, what to expect and the equipment you need.

The `[output] gain_db` trim is applied after the tone, as for programme. `tests/testtone_test.cpp` checks the generator
without hardware (amplitude, fades, square harmonics, limits, timeout).

## Listen (remote monitoring through Icecast)

The **Listen** tab plays the station in the browser, from anywhere you can log in. ompxd encodes audio with the `ffmpeg`
program, sends it to an Icecast mount as a source client, and relays that mount to logged-in browsers as `/listen.mp3`,
so only port 8080 has to be reachable from outside, and nobody hears it without a login. You choose what to hear in
the tab, any time: **program** (after the processor, as it modulates; 100 % modulation = digital full scale), the
**on-air source** before processing, or the **primary** / **backup** input.

```sh
sudo apt-get install ffmpeg icecast2        # install.sh installs ffmpeg; Icecast can be on another machine
sh tests/monitor_check.sh                   # names the first thing that is wrong
```

Add the `[monitor]` section from `etc/ompxd.conf` to `/etc/ompx/ompxd.conf` (install.sh never overwrites your config), set
`enabled=true`, the Icecast host, port, mount and source password, and restart. Put the password in `password_file` (a file
only the `ompx` group can read), because the config file itself is world-readable. Operators can use Listen; the
password is visible to local users in the process list while ffmpeg runs.

If you hear nothing, use the tab itself to split the problem: pick **Test tone** and press Listen. A tone means Icecast, the
relay and your browser are fine, and the fault is the audio: pick the real source and read **level at the feed**, where
*SILENT* means no audio reaches the feed from that source. No tone means the path is broken: the line above it shows the
feed state and the reason (wrong password, Icecast unreachable, ffmpeg missing).

It runs several seconds behind the air (encoder, Icecast and browser buffers): good for hearing what is going out, not for
timing. The audio thread only copies audio into a ring buffer; if ffmpeg or Icecast stalls, dies or is missing, the feed
drops audio and retries (5 s, up to 60 s) and the on-air engine is not affected. At most four browsers listen at once.
`proxy=false` plays `listen_url` directly instead (then anyone who can reach Icecast hears it).

## Users

The web UI has one main user, **admin**, whose password is the `[web] password_file` (set or reset on the PowerEdge with
`sudo /opt/ompx/bin/ompxd --set-password`). An admin can add more users in **Account → Users**; they are kept in
`web.users` beside the password file (same hash scheme). Two roles:

- **admin**: everything, including Settings/Config, restarting the engine and managing users.
- **operator**: status, source switching, scope/FFT, logs and their own password; no config, restart or users.

Logging in without a user name still means `admin`. Changing or resetting a user's password, or deleting the user, logs
that user out everywhere. If `web.users` cannot be written, run `sudo sh install.sh` (it makes `/etc/ompx` group-writable).
