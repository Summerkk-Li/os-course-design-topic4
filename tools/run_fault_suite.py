#!/usr/bin/env python3
"""Automated serial test runner to capture baseline + 5 fault logs via AT commands."""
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
    # 0. Baseline + normal/fault waveform toggle + Huawei IoTDA MQTT publish verification
    run_capture("00_baseline.log", 26.0, ["2.0:AT+T4STAT", "10.0:AT+T4FAULT", "18.0:AT+T4FAULT", "23.0:AT+T4STAT"])
    # 1. Fault 1: Heavy DFT inside 1kHz ISR (auto-exits in 24s)
    run_capture("01_fault1_isr_fft.log", 30.0, ["1.0:AT+T4F1", "27.0:AT+T4STAT"])
    # 2. Fault 3: Single-buffer race without sync (auto-exits in 16s)
    run_capture("03_fault3_single_buf_race.log", 20.0, ["1.0:AT+T4F3", "18.0:AT+T4STAT"])
    # 3. Fault 4: Whole-frame big packet dynamic allocation spike (3 rounds)
    run_capture("04_fault4_big_packet_spike.log", 16.0, ["1.0:AT+T4F4", "13.0:AT+T4STAT"])
    # 4. Fault 2: Dynamic per-frame 8KB malloc exhaustion without NULL check (may crash/reboot)
    run_capture("02_fault2_malloc_fail.log", 22.0, ["1.0:AT+T4F2"], stop_pattern="ALLOC_FAIL_NULL")
    time.sleep(6.0)  # Wait for reboot & Wi-Fi recovery if board rebooted
    # 5. Fault 5: Undersized task stack overflow (may crash/reboot)
    run_capture("05_fault5_stack_overflow.log", 18.0, ["2.0:AT+T4F5"], stop_pattern="stack overflow")
    return 0


if __name__ == "__main__":
    sys.exit(main())
