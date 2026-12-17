#!/usr/bin/env python3
"""Key client for the level-1 bench build (env v2_bench_l1, #756): sends single-character keys
over the S3's USB serial port and prints what the board logs back.

Keys: a = point left, l = point right, u = undo the last point, n = next game, q = leave the
tournament. Any other character is ignored by the board (and echoes nothing).

The port is the S3's USB-Serial-JTAG, where DTR/RTS drive EN/BOOT: both are held low before the
port opens, so opening it does not reset the chip. The port is open only while sending, so esptool
and the monitor can use it in between (Windows opens a COM port exclusively).

Needs `pip install pyserial`. Never imported by the build.

Usage:
  python helpers/level1_keys.py COMx aaal          four keys, 0.2 s apart, then 1 s of log
  python helpers/level1_keys.py COMx n --read 3    one key, then 3 s of log
  python helpers/level1_keys.py COMx x             probe: an ignored byte (must not reset the board)
"""

import argparse
import sys
import time

sys.dont_write_bytecode = True

try:
    import serial
except ImportError:
    sys.exit("pyserial is missing: pip install pyserial")

KEYS = "alunq"


def open_quietly(port: str) -> "serial.Serial":
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.timeout = 0.1
    s.dtr = False
    s.rts = False
    s.open()
    return s


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", help="the bench board's USB serial port, e.g. COMx or /dev/ttyACMx")
    ap.add_argument("keys", help=f"characters to send; the board acts on {', '.join(KEYS)}")
    ap.add_argument("--gap", type=float, default=0.2, help="seconds between keys (default 0.2)")
    ap.add_argument("--read", type=float, default=1.0, help="seconds of log to print after the last key")
    args = ap.parse_args()

    with open_quietly(args.port) as s:
        for i, c in enumerate(args.keys):
            s.write(c.encode("ascii", "replace"))
            s.flush()
            if i + 1 < len(args.keys):
                time.sleep(args.gap)
        end = time.monotonic() + args.read
        while time.monotonic() < end:
            line = s.readline()
            if line:
                print(line.decode("ascii", "replace").rstrip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
