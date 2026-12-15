#!/usr/bin/env python3
# Prints the firmware's debug lines (B/S/F, see main.c "Debug output").
# Opening the port resets the Nano, so the B line shows up first.

import argparse
import sys
import time

FIELDS = ("st", "hoa", "en", "rearm")


def main():
    p = argparse.ArgumentParser(description="Show the rig firmware's debug output.")
    p.add_argument("--port", default="/dev/ttyUSB0")
    p.add_argument("--baud", type=int, default=250000)
    p.add_argument("--changes", action="store_true",
                   help=f"print S lines only when {', '.join(FIELDS)} change")
    args = p.parse_args()

    import serial

    with serial.Serial(args.port, args.baud, timeout=0.2) as port:
        t0 = time.monotonic()
        buf = b""
        last = None
        try:
            while True:
                buf += port.read(4096)
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode(errors="replace")
                    if args.changes and line.startswith("S"):
                        f = dict(kv.split("=", 1) for kv in line.split()[1:] if "=" in kv)
                        key = tuple(f.get(k) for k in FIELDS)
                        if key == last:
                            continue
                        last = key
                    print(f"{time.monotonic() - t0:7.1f}s  {line}", flush=True)
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    sys.exit(main())
