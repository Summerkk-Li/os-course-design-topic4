#!/usr/bin/env python3
"""Parse Topic 4 serial capture logs and print structured metrics summary."""
import re
import sys
from pathlib import Path


def parse_log(path: Path) -> None:
    text = path.read_text(encoding="utf-8", errors="replace")
    isr_max = []
    isr_drop = []
    calc_us = []
    mem_used = []
    mem_peak = []
    mem_fluc = []
    mqtt_ok = 0
    mqtt_fail = 0
    mqtt_disc = 0
    stacks = {}
    chunks = {}

    for line in text.splitlines():
        m = re.search(r"\[T4\]\[ISR\].*dropped=(\d+).*max=(\d+)us", line)
        if m:
            isr_drop.append(int(m.group(1)))
            isr_max.append(int(m.group(2)))
        m = re.search(r"\[T4\]\[FEAT\].*calc=(\d+)us", line)
        if m:
            calc_us.append(int(m.group(1)))
        m = re.search(r"\[T4\]\[MEM\].*used=(\d+).*peak=(\d+).*fluc=([0-9.]+)%", line)
        if m:
            mem_used.append(int(m.group(1)))
            mem_peak.append(int(m.group(2)))
            mem_fluc.append(float(m.group(3)))
        m = re.search(r"\[T4\]\[STACK\] task=(\S+) size=(\d+) curr=(\d+) peak=(\d+) ratio=([0-9.]+)% ovf=(\d+)", line)
        if m:
            stacks[m.group(1)] = {
                "size": int(m.group(2)),
                "peak": int(m.group(4)),
                "ratio": float(m.group(5)),
                "ovf": int(m.group(6)),
            }
        if "[T4][MQTT] pub_feat ok" in line:
            mqtt_ok += 1
        if "[T4][MQTT] publish fail" in line:
            mqtt_fail += 1
        if "connection_lost" in line or "detected_disconnect" in line:
            mqtt_disc += 1
        m = re.search(r"\[T4\]\[CHUNK\] frame=(\d+) chunk=(\d+)/(\d+) ok", line)
        if m:
            fid, idx, total = int(m.group(1)), int(m.group(2)), int(m.group(3))
            chunks.setdefault(fid, (total, set()))[1].add(idx)

    print(f"=== Log Analysis: {path.name} ===")
    if isr_max:
        print(f"ISR: max_us={max(isr_max)} us, max_dropped={max(isr_drop)}")
    if calc_us:
        print(f"Calc: n={len(calc_us)}, min={min(calc_us)} us, avg={sum(calc_us)/len(calc_us):.1f} us, max={max(calc_us)} us")
    if mem_used:
        print(f"Mem: min_used={min(mem_used)} B, max_used={max(mem_used)} B, peak={max(mem_peak)} B, max_fluc={max(mem_fluc):.2f}%")
    print(f"MQTT: pub_ok={mqtt_ok}, pub_fail={mqtt_fail}, disconnects={mqtt_disc}")
    if stacks:
        print("Stacks:")
        for name, info in stacks.items():
            print(f"  - {name}: peak={info['peak']}/{info['size']} ({info['ratio']:.1f}%), ovf={info['ovf']}")
    if chunks:
        complete = sum(1 for total, seen in chunks.values() if len(seen) == total)
        print(f"Chunks: complete_frames={complete}/{len(chunks)}")


if __name__ == "__main__":
    for p in sys.argv[1:]:
        parse_log(Path(p))
