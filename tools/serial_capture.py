#!/usr/bin/env python3
"""Timestamped serial log capture utility for H3863 Topic 4 experiments."""
import argparse
import sys
import time
from datetime import datetime
import serial


def main() -> int:
    parser = argparse.ArgumentParser(description="Capture timestamped serial logs from H3863.")
    parser.add_argument("--port", default="/dev/ttyUSB0", help="Serial port device")
    parser.add_argument("--baud", type=int, default=115200, help="Serial baud rate")
    parser.add_argument("--out", required=True, help="Output log file path")
    parser.add_argument("--duration", type=float, default=30.0, help="Capture duration in seconds")
    parser.add_argument("--send", action="append", default=[], help="AT command to send (format: delay_sec:CMD)")
    parser.add_argument("--stop-pattern", default="", help="Optional substring to stop early after matching")
    parser.add_argument("--stop-after", type=float, default=3.0, help="Extra seconds after stop-pattern match")
    args = parser.parse_args()

    scheduled = []
    for item in args.send:
        if ":" in item:
            d_str, cmd = item.split(":", 1)
            scheduled.append([float(d_str), cmd, False])
        else:
            scheduled.append([1.0, item, False])

    count = 0
    buf = bytearray()
    start_ts = time.monotonic()
    matched_ts = None

    with serial.Serial(args.port, args.baud, timeout=0.05) as ser, open(args.out, "w", encoding="utf-8") as fp:
        header = f"# Capture started: {datetime.now().isoformat()} port={args.port} baud={args.baud} duration={args.duration}s"
        print(header, flush=True)
        fp.write(header + "\n")
        fp.flush()

        try:
            while True:
                now_mono = time.monotonic()
                elapsed = now_mono - start_ts

                for entry in scheduled:
                    if not entry[2] and elapsed >= entry[0]:
                        cmd_str = entry[1]
                        ser.write((cmd_str + "\r\n").encode("ascii"))
                        ser.flush()
                        entry[2] = True
                        ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
                        note = f"[SEND] [{ts}] >>> {cmd_str}"
                        print(note, flush=True)
                        fp.write(note + "\n")
                        fp.flush()

                if args.duration > 0 and elapsed >= args.duration:
                    break
                if matched_ts is not None and (now_mono - matched_ts) >= args.stop_after:
                    break

                data = ser.read(ser.in_waiting or 1)
                if not data:
                    continue

                for b in data:
                    if b == 10:
                        if buf:
                            count += 1
                            ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
                            msg = buf.decode("utf-8", errors="replace").rstrip("\r")
                            line = f"[{count:04d}] [{ts}] {msg}"
                            print(line, flush=True)
                            fp.write(line + "\n")
                            fp.flush()
                            buf.clear()
                            if args.stop_pattern and matched_ts is None and args.stop_pattern in msg:
                                matched_ts = time.monotonic()
                    elif b != 13:
                        buf.append(b)
        except KeyboardInterrupt:
            pass

        footer = f"# Capture ended: {datetime.now().isoformat()} lines={count} elapsed={time.monotonic() - start_ts:.2f}s"
        print(footer, flush=True)
        fp.write(footer + "\n")
        fp.flush()

    return 0


if __name__ == "__main__":
    sys.exit(main())
