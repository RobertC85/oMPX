#!/usr/bin/env python3
"""tone_stream.py: a paced fake Icecast that serves test tones as an endless WAV stream
Checks:   nothing (a helper for other tests); runs until stopped
Needs:    python3, a free port
Runs on:  both                           Goes on air: no
Usage:    python3 tests/tone_stream.py PORT [--left 440] [--right 660] [--dbfs -10] [--title TEXT] [--speed 1.0] [--clock STATUS.json]

A minimal paced "Icecast" for tests: an endless 48 kHz 16-bit stereo WAV stream of test tones over HTTP,
sent in real time (or --speed times real time), with ICY StreamTitle metadata when the client asks for it.

  --clock: pace by the engine's own audio clock (its status file's block count) instead of the wall clock, staying
           2.5 s ahead of it. Then a machine slower than real time (an emulated VM) gets the stream at the rate it
           consumes it, as a real-time one would, instead of overflowing its buffer.
Binds 127.0.0.1 only. Stop it with a signal; clients then see the connection drop."""
import json, math, socketserver, struct, sys, threading, time
from http.server import BaseHTTPRequestHandler, HTTPServer

a = sys.argv[1:]
if not a: sys.exit(__doc__)
PORT = int(a[0]); L, R, DB, TITLE, SPEED, CLOCK = 440.0, 660.0, -10.0, '', 1.0, ''
i = 1
while i < len(a):
    k, v = a[i], a[i + 1]; i += 2
    if k == '--left': L = float(v)
    elif k == '--right': R = float(v)
    elif k == '--dbfs': DB = float(v)
    elif k == '--title': TITLE = v
    elif k == '--speed': SPEED = float(v)
    elif k == '--clock': CLOCK = v
    else: sys.exit('unknown option ' + k)

def engine_seconds():   # audio the engine has produced so far (0 until its status file exists)
    try: return json.load(open(CLOCK))['blocks'] * 0.06
    except Exception: return 0.0

FS = 48000; CHUNK = 2400   # 50 ms
AMP = 32767 * 10 ** (DB / 20)
# one second of audio (integer-Hz tones repeat every second, so the loop is seamless)
SECOND = b''.join(struct.pack('<hh', int(round(AMP * math.sin(2 * math.pi * L * n / FS))),
                              int(round(AMP * math.sin(2 * math.pi * R * n / FS)))) for n in range(FS))
HEADER = b'RIFF' + struct.pack('<I', 0xFFFFFFFF) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, FS, FS * 4, 4, 16) + \
         b'data' + struct.pack('<I', 0xFFFFFFFF)
METAINT = 16000

class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def log_message(self, *x): pass
    def do_GET(self):
        icy = self.headers.get('Icy-MetaData') == '1' and TITLE
        self.send_response(200); self.send_header('Content-Type', 'audio/wav')
        if icy: self.send_header('icy-metaint', str(METAINT)); self.send_header('icy-name', 'oMPX test tones')
        self.end_headers()
        meta = b''
        if icy:
            m = ("StreamTitle='%s';" % TITLE.replace("'", "")).encode('utf-8')
            n = (len(m) + 15) // 16; meta = bytes([n]) + m + b'\0' * (16 * n - len(m))
        since = 0   # audio bytes since the last metadata block
        def send(b):
            nonlocal since
            while b:
                if icy and since == METAINT: self.wfile.write(meta); since = 0
                take = len(b) if not icy else min(len(b), METAINT - since)
                self.wfile.write(b[:take]); since += take; b = b[take:]
        try:
            send(HEADER)
            t0 = time.time(); sent = 0; pos = 0; lim = -1.0
            while True:
                end = pos + CHUNK * 4
                chunk = SECOND[pos:end] if end <= len(SECOND) else SECOND[pos:] + SECOND[:end - len(SECOND)]
                pos = end % len(SECOND)
                send(chunk); sent += CHUNK
                if CLOCK:
                    start = getattr(self, 'start', None)
                    if start is None: start = self.start = engine_seconds()   # this connection's start, engine time
                    # read the status file only once caught up: on an emulated machine reading it for every 50 ms
                    # chunk is slower than real time, and the stream would starve an engine that runs at real time
                    while sent / FS > lim:
                        lim = engine_seconds() - start + 2.5
                        if sent / FS > lim: time.sleep(0.05)
                    continue
                ahead = t0 + sent / FS / SPEED - time.time() - 0.5   # keep about half a second ahead of real time
                if ahead > 0: time.sleep(ahead)
        except (BrokenPipeError, ConnectionResetError): pass

class S(socketserver.ThreadingMixIn, HTTPServer): daemon_threads = True; allow_reuse_address = True
S(('127.0.0.1', PORT), H).serve_forever()
