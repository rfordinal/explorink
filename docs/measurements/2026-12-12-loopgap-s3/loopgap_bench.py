#!/usr/bin/env python3
"""T-266 step 1 bench: drive map redraws with `pos`, then read CMD:LOOPGAP.

Holds one port open for the whole run, so the log and the commands share it.
Never touches dtr/rts (tools/mapcmd.py open_port() has why).
"""
import argparse
import sys
import threading
import time

import serial


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--seconds", type=float, default=120)
    ap.add_argument("--interval", type=float, default=2.0)
    ap.add_argument("--lat", type=float, default=48.3330)
    ap.add_argument("--lon", type=float, default=17.3070)
    ap.add_argument("--step", type=float, default=0.004, help="degrees per step, alternating lat/lon")
    ap.add_argument("--alt", nargs=2, type=float, metavar=("LAT", "LON"),
                    help="alternate between --lat/--lon and this point: a full recompose every step")
    ap.add_argument("--no-pos", action="store_true", help="settled map: send nothing, just read gaps")
    ap.add_argument("--log", required=True)
    args = ap.parse_args()

    link = serial.Serial()
    link.port = args.port
    link.baudrate = 115200
    link.timeout = 0.2
    link.exclusive = True
    link.open()

    log = open(args.log, "w", buffering=1)
    stop = threading.Event()
    lines = []

    def reader():
        buf = b""
        while not stop.is_set():
            chunk = link.read(4096)
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                text = raw.decode("utf-8", "replace").rstrip("\r")
                lines.append(text)
                log.write(f"{time.time():.3f} {text}\n")

    t = threading.Thread(target=reader, daemon=True)
    t.start()

    def send(text):
        log.write(f"{time.time():.3f} >>> {text}\n")
        link.write((text + "\n").encode())
        link.flush()

    send("info")
    time.sleep(1.5)
    send("CMD:LOOPGAP")  # reset the window
    time.sleep(1.5)

    start = time.time()
    i = 0
    lat, lon = args.lat, args.lon
    while time.time() - start < args.seconds:
        if not args.no_pos:
            if args.alt:
                lat, lon = (args.alt if i % 2 == 0 else (args.lat, args.lon))
            elif i % 2 == 0:
                lat += args.step
            else:
                lon += args.step
            send(f"pos {lat:.5f} {lon:.5f}")
        i += 1
        time.sleep(args.interval)

    mark = len(lines)
    send("CMD:LOOPGAP")
    deadline = time.time() + 10
    while time.time() < deadline and not any("LOOPGAP_END" in l for l in lines[mark:]):
        time.sleep(0.1)
    stop.set()
    t.join(1)
    link.close()

    on = False
    for l in lines[mark:]:
        if "LOOPGAP_BEGIN" in l:
            on = True
        if on:
            print(l)
        if "LOOPGAP_END" in l:
            break
    if not on:
        print("NO LOOPGAP REPLY", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
