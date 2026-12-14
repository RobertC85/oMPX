#!/usr/bin/env python3
"""ompx-scope-bridge: read one ALSA capture stream and broadcast scope frames to WebSocket clients.

ompxd's web server proxies ws://HOST:8080/api/scope to this bridge (127.0.0.1:8765), and the kiosk page draws the
oscilloscope and FFT from the frames. The bridge captures the composite from a capture device (the Juli@'s line input
looped back from its output, or an ALSA loopback), so it needs no access to the engine.

Frame (JSON text message, about 15 per second):
    {"sample_rate": 192000, "source_sample_rate": 192000, "scale": 32768, "samples": [int, ...]}
    sample / scale = the normalised value (-1..1). Integers keep the message small (about 27 KB).
Status (JSON text messages): {"info": "bridge ... capturing ..."} to every client that connects, and
    {"error": "why there is no data"} when capture fails (also to a client that connects while it is failing).

Settings (environment; the init script passes on what /etc/default/ompxd exports):
    OMPX_SCOPE_DEVICE        ALSA capture device               default hw:1,0   (list them with: arecord -l)
    OMPX_SCOPE_SAMPLE_RATE   capture rate, Hz                  default 192000
    OMPX_SCOPE_CHANNELS      channels of the capture device    default 2
    OMPX_SCOPE_CHANNEL       left | right | mix                default left     (the composite is always on the left;
                                                                              "mix" halves it when right_channel=silent)
    OMPX_SCOPE_FORMAT        auto | S16_LE | S32_LE             default auto     (auto tries S16_LE, then S32_LE: cards
                                                                              such as the Juli@'s ICE1724 capture only 32-bit)
    OMPX_SCOPE_FRAME_SAMPLES samples per frame                 default 4096
    OMPX_SCOPE_FPS           frames sent per second, at most   default 15
    OMPX_SCOPE_DECIMATE      average N samples into one        default 1        (1 = the full 192 kHz: the FFT then
                                                                              reaches 96 kHz and shows pilot, RDS, SCA)
    OMPX_SCOPE_HOST / _PORT  where the bridge listens          default 127.0.0.1:8765 (ompxd proxies to this port)
    OMPX_SCOPE_LOG           log file                          default /var/log/ompx/scope-bridge.log (else stdout)
"""

import asyncio
import json
import os
import shutil
import sys
import time
from array import array

import websockets

DEVICE = os.environ.get("OMPX_SCOPE_DEVICE", "hw:1,0")
SAMPLE_RATE = int(os.environ.get("OMPX_SCOPE_SAMPLE_RATE", "192000"))
CHANNELS = int(os.environ.get("OMPX_SCOPE_CHANNELS", "2"))
CHANNEL = os.environ.get("OMPX_SCOPE_CHANNEL", "left").lower()
FRAME_SAMPLES = int(os.environ.get("OMPX_SCOPE_FRAME_SAMPLES", "4096"))
MAX_FPS = float(os.environ.get("OMPX_SCOPE_FPS", "15"))
DECIMATE = max(1, int(os.environ.get("OMPX_SCOPE_DECIMATE", "1")))
WS_HOST = os.environ.get("OMPX_SCOPE_HOST", "127.0.0.1")
WS_PORT = int(os.environ.get("OMPX_SCOPE_PORT", "8765"))
LOG_FILE = os.environ.get("OMPX_SCOPE_LOG", "/var/log/ompx/scope-bridge.log")

BRIDGE_VERSION = "0.6.6"
FORMAT = os.environ.get("OMPX_SCOPE_FORMAT", "auto").upper()
FORMATS = ["S16_LE", "S32_LE"] if FORMAT == "AUTO" else [FORMAT]
fmt_index = 0               # which of FORMATS arecord is run with; moves on when the card refuses one
ARECORD = shutil.which("arecord") or "/usr/bin/arecord"
READ_TIMEOUT = 5.0          # no audio from arecord for this long: restart it
RETRY_DELAY = 2.0

# All connected clients receive the same frames.
clients = set()
capture_info = "starting"   # what the bridge is doing now, shown by the browser
stderr_text = ""            # everything arecord printed in this run
capture_error = ""          # why capture is failing right now ("" = fine)
broadcast_task = None


def log(text):
    line = time.strftime("%Y-%m-%d %H:%M:%S ") + text + "\n"
    try:
        with open(LOG_FILE, "a") as f:
            f.write(line)
    except OSError:
        sys.stdout.write(line)
        sys.stdout.flush()


def set_channel(name):
    global CHANNEL
    if name != CHANNEL:
        CHANNEL = name
        log(f"scope channel: {CHANNEL}")


async def send_one(ws, message):
    try:
        await asyncio.wait_for(ws.send(message), timeout=1.0)
    except (asyncio.TimeoutError, websockets.ConnectionClosed, OSError):
        clients.discard(ws)


async def broadcast(message):
    """Send one message to every client; a client that cannot keep up is dropped."""
    if clients:
        await asyncio.gather(*(send_one(ws, message) for ws in tuple(clients)))


def make_frame(raw, fmt):
    values = array("h" if fmt == "S16_LE" else "i")
    values.frombytes(raw)
    if sys.byteorder == "big":
        values.byteswap()
    if fmt != "S16_LE":
        values = array("h", [v >> 16 for v in values])      # 32-bit samples to the 16-bit range

    if CHANNELS == 1:
        mono = values.tolist()
    elif CHANNELS == 2 and CHANNEL == "mix":
        mono = [(a + b) >> 1 for a, b in zip(values[0::2], values[1::2])]
    elif CHANNEL == "right" and CHANNELS >= 2:
        mono = values[1::CHANNELS].tolist()
    else:
        mono = values[0::CHANNELS].tolist()

    if DECIMATE > 1:
        # Average N samples into one (a crude low-pass, so the display does not alias).
        n = len(mono) // DECIMATE * DECIMATE
        mono = [sum(mono[i:i + DECIMATE]) // DECIMATE for i in range(0, n, DECIMATE)]

    return json.dumps({
        "sample_rate": SAMPLE_RATE // DECIMATE,
        "source_sample_rate": SAMPLE_RATE,
        "scale": 32768,
        "samples": mono,
    }, separators=(",", ":"))


async def drain_stderr(proc):
    """Keep arecord's last error line, so the browser can say why there is no signal."""
    global capture_error, stderr_text
    while True:
        line = await proc.stderr.readline()
        if not line:
            return
        text = line.decode(errors="replace").strip()
        if text:
            if not stderr_text:
                capture_error = text[:200]      # the first line says what failed; the rest are details
            stderr_text += " " + text
            log("arecord: " + text)


async def capture_and_broadcast():
    """Own the single arecord process; retry capture if it exits or fails."""
    global capture_error, capture_info, broadcast_task, fmt_index, stderr_text
    min_interval = 1.0 / MAX_FPS if MAX_FPS > 0 else 0.0

    while True:
        proc = None
        err_task = None
        stderr_text = ""
        fmt = FORMATS[fmt_index % len(FORMATS)]
        frame_bytes = FRAME_SAMPLES * CHANNELS * (2 if fmt == "S16_LE" else 4)
        try:
            proc = await asyncio.create_subprocess_exec(
                ARECORD, "-q", "-D", DEVICE, "-t", "raw", "-f", fmt,
                "-r", str(SAMPLE_RATE), "-c", str(CHANNELS),
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
            )
            err_task = asyncio.create_task(drain_stderr(proc))
            capture_info = f"{DEVICE} {SAMPLE_RATE} Hz {fmt}"
            log(f"capturing {capture_info}, {CHANNELS} ch (using {CHANNEL})")
            last_sent = 0.0

            while True:
                raw = await asyncio.wait_for(proc.stdout.readexactly(frame_bytes), READ_TIMEOUT)
                if capture_error:
                    capture_error = ""
                    log(f"capture is delivering audio ({fmt})")

                now = time.monotonic()
                if now - last_sent < min_interval or not clients:
                    continue            # drop this frame: the pipe must keep being read
                last_sent = now

                # A slow client must never stall the capture: if the previous broadcast is still
                # running, drop this frame instead of waiting for it.
                if broadcast_task is None or broadcast_task.done():
                    broadcast_task = asyncio.create_task(broadcast(make_frame(raw, fmt)))

        except asyncio.CancelledError:
            raise
        except asyncio.TimeoutError:
            capture_error = capture_error or f"no audio from {DEVICE} for {READ_TIMEOUT:.0f} s"
        except asyncio.IncompleteReadError:
            capture_error = capture_error or f"capture of {DEVICE} ended"
        except Exception as exc:
            capture_error = capture_error or f"capture error: {exc}"
        finally:
            if err_task is not None:
                err_task.cancel()
            if proc is not None and proc.returncode is None:
                proc.terminate()
                try:
                    await asyncio.wait_for(proc.wait(), timeout=2)
                except asyncio.TimeoutError:
                    proc.kill()
                    await proc.wait()

        if "format" in stderr_text.lower() and len(FORMATS) > 1:
            fmt_index += 1                  # the card refused this sample format: try the next one
            log(f"sample format {fmt} refused, trying {FORMATS[fmt_index % len(FORMATS)]}")
        log(f"{capture_error}; retrying in {RETRY_DELAY:.0f} seconds")
        await broadcast(json.dumps({"error": capture_error}))
        await asyncio.sleep(RETRY_DELAY)


# path=None: websockets 8-9 (Devuan Chimaera) call handler(ws, path), 10.1 and later call handler(ws).
async def handle_client(ws, path=None):
    """Register a client; capture is shared and isn't started per client."""
    clients.add(ws)
    try:
        await ws.send(json.dumps({"info": f"bridge {BRIDGE_VERSION}, {capture_info}", "channel": CHANNEL}))
        if capture_error:
            await ws.send(json.dumps({"error": capture_error}))
        # The browser mostly receives frames; read what it sends (channel choice, close).
        async for message in ws:
            # {"channel": "left" | "right" | "mix"}: which channel of the capture to show (the page's channel selector)
            try:
                wanted = json.loads(message).get("channel")
            except (ValueError, AttributeError):
                continue
            if wanted in ("left", "right", "mix"):
                set_channel(wanted)
    except websockets.ConnectionClosed:
        pass
    finally:
        clients.discard(ws)


async def main():
    capture_task = asyncio.create_task(capture_and_broadcast())
    try:
        # compression=None: permessage-deflate would cost CPU on every frame for no gain on a LAN.
        async with websockets.serve(handle_client, WS_HOST, WS_PORT,
                                    max_size=1_000_000, compression=None,
                                    ping_interval=20, ping_timeout=20):
            log(f"scope bridge listening on ws://{WS_HOST}:{WS_PORT}/api/scope")
            await asyncio.Future()
    finally:
        capture_task.cancel()
        try:
            await capture_task
        except asyncio.CancelledError:
            pass


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
