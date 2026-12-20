#!/usr/bin/env python3
"""Run end-to-end hardware verification on H3863: Opt 1~4 + remaining Fault 1/3/4/5."""
import subprocess
import sys
import time
from pathlib import Path

PY = "/home/zou/project/bearpi-pico_h3863_new/.venv/bin/python3"
CAP = "/home/zou/project/os-course-design-topic4/tools/serial_capture.py"
LOGS = Path("/home/zou/project/os-course-design-topic4/logs")


def run_capture(out_name: str, duration: float, sends: list[str], stop_pattern: str = "") -> None:
    cmd = [PY, CAP, "--out", str(LOGS / out_name), "--duration", str(duration)]
    for s in sends:
        cmd.extend(["--send", s])
    if stop_pattern:
        cmd.extend(["--stop-pattern", stop_pattern, "--stop-after", "3.0"])
    print(f"\n========== Running {out_name} ==========", flush=True)
    subprocess.run(cmd, check=False)


def main() -> int:
    LOGS.mkdir(parents=True, exist_ok=True)
    # 1. Opt 1~4 full steady-state + chunked upload + normal/fault wave toggle + rate test
    run_capture(
        "06_opt_all_verified.log",
        55.0,
        [
            "4.0:AT+T4STAT",
            "12.0:AT+T4WAVE",
            "22.0:AT+T4FAULT",
            "30.0:AT+T4WAVE",
            "38.0:AT+T4FAULT",
            "42.0:AT+T4R2000",
            "48.0:AT+T4R1000",
            "52.0:AT+T4STAT",
        ],
    )
    # 2. Fault 3: Single-buffer race (now with 130ms delay causing ~130 overwritten samples)
    run_capture("03_fault3_single_buf_race.log", 20.0, ["1.0:AT+T4F3", "18.0:AT+T4STAT"])
    # 3. Fault 4: Whole-frame big packet dynamic alloc (+80KB spike, now while MQTT online)
    run_capture("04_fault4_big_packet_spike.log", 18.0, ["1.0:AT+T4F4", "15.0:AT+T4STAT"])
    # 4. Fault 1: Heavy DFT inside 1kHz ISR (38s load exceeding 30s keepalive -> drops + MQTT disconnect)
    run_capture("01_fault1_isr_fft.log", 46.0, ["1.0:AT+T4F1", "42.0:AT+T4STAT"])
    # 5. Fault 5: Undersized stack (0x600/0x800) -> real stack overflow & reboot
    run_capture("05_fault5_stack_overflow.log", 18.0, ["1.0:AT+T4F5"], stop_pattern="stack overflow")
    time.sleep(2.0)
    return 0


if __name__ == "__main__":
    sys.exit(main())
