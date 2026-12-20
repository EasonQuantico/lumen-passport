#!/usr/bin/env python3
"""End-to-end smoke probe: push bands to the device over WSS and assert it stays healthy.

This is the "40 s soak" from the review list, in a form CI can run: a plain Python client
(no browser, no phone) that

* connects to ``wss://<device>/ws`` and sends a protocol-correct ``hello``;
* pushes 3:4 bands the way the web console does (``Protocol.BAND_ROWS`` x the band
  count from the firmware header, so a geometry change keeps the probe honest);
* reads the device's 1 Hz ``state`` heartbeat and its ``ack``/``bye`` replies;
* fails (exit 1) on any of: no session, any error ack, a ``bye``, fps stuck at 0,
  or the heartbeat going silent for > 4 s.

Usage (needs the ``websockets`` package, which is optional for the firmware build):

    python tools/backscreen/probe.py --url https://192.168.4.1/ --token <16..128 chars> \\
        --seconds 40 [--fps 3]

Exit codes: 0 PASS, 1 FAIL, 2 bad arguments / missing dependency.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import pathlib
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "protocol" / "tools"))

import reference_codec as ref  # noqa: E402

def load_geometry() -> tuple[int, int, int, int]:
    """(w, status_h, band_rows, view_h) straight from render.h."""
    header = (ROOT / "components" / "render" / "include" / "render.h").read_text(encoding="utf-8")
    import re

    def macro(name: str) -> int:
        m = re.search(r"#define\s+%s\s+(\d+)" % name, header)
        if not m:
            raise SystemExit("cannot find %s in render.h" % name)
        return int(m.group(1))

    return macro("RENDER_VIEW_W"), macro("RENDER_STATUS_H"), macro(
        "RENDER_VIEW_BAND_ROWS"), macro("RENDER_VIEW_H")


def make_band(w: int, rows: int, seq: int, ts_ms: int) -> bytes:
    """A recognisable band: horizontal gradient plus a moving diagonal marker."""
    payload = bytearray(w * rows * 2)
    for y in range(rows):
        for x in range(w):
            r = (x * 255) // max(1, w - 1)
            g = 40 + (y * 180) // max(1, rows - 1)
            b = 60 if ((x + y + seq * 3) % 24) < 12 else 190
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3)
            o = (y * w + x) * 2
            payload[o] = v & 0xFF
            payload[o + 1] = (v >> 8) & 0xFF
    return ref.encode_frame(bytes(payload), seq=seq, ts_ms=ts_ms, y0=20, rows=rows, w=w,
                            h=320)


async def run(args) -> int:
    try:
        import websockets  # noqa: F401
    except ImportError:
        print("FAIL: the 'websockets' package is not installed (pip install websockets)")
        return 2

    w, status_h, band_rows, view_h = load_geometry()
    bands = view_h // band_rows
    url = args.url.rstrip("/").replace("https://", "wss://").replace("http://", "ws://") + "/ws"
    print(f"probe: {url}  geometry={w}x{view_h} @y{status_h}  {bands} x {band_rows} rows")

    deadline = time.time() + args.seconds
    states: list[dict] = []
    errors: list[str] = []
    got_bye = False

    import ssl

    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE

    async with websockets.connect(url, ssl=ctx, open_timeout=10,
                                 ping_interval=None, max_size=1 << 20) as ws:
        await ws.send(json.dumps({
            "t": "hello", "v": 1, "proto": "passport-backscreen/1",
            "device_id": "lumen-probe", "fw_ver": "probe",
            "token": args.token,
            "caps": {"w": w, "h": 320, "formats": [1], "max_payload": 16384, "fps_max": 6},
        }))

        seq = 0
        next_send = 0.0
        interval = 1.0 / max(0.5, args.fps)
        last_state = time.time()

        async def reader():
            nonlocal got_bye, last_state
            while time.time() < deadline:
                try:
                    msg = await asyncio.wait_for(ws.recv(), timeout=1.0)
                except asyncio.TimeoutError:
                    continue
                except Exception as exc:  # closed by device
                    errors.append("socket closed: %r" % (exc,))
                    return
                if isinstance(msg, bytes):
                    continue
                try:
                    obj = json.loads(msg)
                except ValueError:
                    errors.append("non-JSON text frame: %r" % msg[:60])
                    continue
                if obj.get("t") == "state":
                    states.append(obj)
                    last_state = time.time()
                    print("state n=%-3s fps=%-2s drop=%-3s seq_last=%-5s heap?=%s"
                          % (obj.get("n"), obj.get("fps"), obj.get("dropped"),
                             obj.get("seq_last"), obj.get("heap")))
                elif obj.get("t") == "ack":
                    if obj.get("code", 0) != 0:
                        errors.append("ack code %s seq %s" % (obj.get("code"), obj.get("seq")))
                elif obj.get("t") == "bye":
                    got_bye = True
                    errors.append("bye: %s" % obj.get("reason"))

        reader_task = asyncio.create_task(reader())
        while time.time() < deadline and not errors:
            now = time.time()
            if now >= next_send:
                for b in range(bands):
                    if time.time() >= deadline:
                        break
                    seq += 1
                    # ts 是 u32 毫秒时间戳:秒级 epoch 乘 1000 会溢出 2^32,截断即可
                    frame = make_band(w, band_rows, seq, int(now * 1000) & 0xFFFFFFFF)
                    await ws.send(frame)
                    await asyncio.sleep(0)
                next_send = now + interval
            await asyncio.sleep(0.02)

        reader_task.cancel()

    faults = []
    if got_bye:
        faults.append("device sent bye")
    if errors:
        faults.extend(errors[:5])
    if len(states) < 3:
        faults.append("only %d state heartbeats (expected >= 3)" % len(states))
    fps_seen = [s.get("fps", 0) for s in states]
    if fps_seen and max(fps_seen) < 1:
        faults.append("device never reported fps >= 1 (got %s)" % fps_seen[-5:])
    if states and (time.time() - last_state) > 4:
        faults.append("heartbeat went silent for %.1f s" % (time.time() - last_state))

    if faults:
        print("FAIL: " + "; ".join(faults))
        return 1
    print("PASS: %d bands, %d heartbeats, max fps %s" %
          (seq, len(states), max(fps_seen) if fps_seen else 0))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="WSS band-push smoke probe for the backscreen.")
    ap.add_argument("--url", default="https://192.168.4.1/", help="device base URL")
    ap.add_argument("--token", required=True, help="16..128 char session token shown on device")
    ap.add_argument("--seconds", type=float, default=40.0, help="how long to keep pushing")
    ap.add_argument("--fps", type=float, default=1.0,
                    help="pictures per second to offer; the device drops bands above its cap, "
                         "so keep this at/below the firmware fps_cap for a clean run")
    args = ap.parse_args(argv)
    if not (16 <= len(args.token) <= 128):
        print("FAIL: token must be 16..128 chars")
        return 2
    try:
        return asyncio.run(run(args))
    except OSError as exc:
        print("FAIL: cannot reach %s (%r)" % (args.url, exc))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
