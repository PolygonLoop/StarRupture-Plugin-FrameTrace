#!/usr/bin/env python3
"""
StarFrameTrace sidecar: GPU and VM numbers the game can't see itself under Proton.

Runs on the Linux side while you play. Every half second it reads, from NVIDIA's nvidia-smi:
GPU load, memory-controller load, VRAM used, graphics and memory clocks, temperature, power draw
and limit, and the GPU's throttle reasons; and from /proc/stat: steal time (inside a VM, time the
host ran something else while this machine's CPUs wanted to run) and I/O wait. It writes the
latest values to <logs dir>/FrameTraceGpu.live, which StarFrameTrace reads once a second for its
overlay and session file, and keeps a CSV log next to it.

Usage:
    python3 frametrace_sidecar.py --logs-dir "<StarRupture>/Binaries/Win64/ModLoader/Logs"

Options:
    --gpu N           which GPU (nvidia-smi index, default 0)
    --interval-ms MS  how often (default 500)
    --no-csv          don't keep the CSV log

Stop with Ctrl+C; the live file is removed, and the overlay then shows "No GPU data".
Needs Python 3.8+. Without nvidia-smi (or with another GPU vendor) it still writes steal time and
I/O wait.
"""

import argparse
import datetime as dt
import os
import shutil
import signal
import subprocess
import sys
import time

LIVE_NAME = "FrameTraceGpu.live"

# Output key -> nvidia-smi fields to try, in order (names differ between driver versions).
FIELDS = [
    ("util", ["utilization.gpu"]),
    ("memutil", ["utilization.memory"]),
    ("vram_used", ["memory.used"]),
    ("vram_total", ["memory.total"]),
    ("clk", ["clocks.gr", "clocks.current.graphics"]),
    ("memclk", ["clocks.mem", "clocks.current.memory"]),
    ("temp", ["temperature.gpu"]),
    ("power", ["power.draw.instant", "power.draw", "power.draw.average"]),
    ("plimit", ["power.limit", "enforced.power.limit"]),
    ("throttle", ["clocks_event_reasons.active", "clocks_throttle_reasons.active"]),
]


def probe_fields(smi, gpu):
    """The fields this driver answers, as [(key, field)]."""
    usable = []
    for key, candidates in FIELDS:
        for field in candidates:
            try:
                run = subprocess.run([smi, "--query-gpu=" + field, "--format=csv,noheader,nounits", "-i", str(gpu)],
                                     capture_output=True, text=True, timeout=10)
            except (OSError, subprocess.TimeoutExpired):
                continue
            if run.returncode == 0 and run.stdout.strip() and "not a valid field" not in run.stdout.lower():
                usable.append((key, field))
                break
    return usable


class CpuStat:
    """Steal and I/O wait, as a share of all CPU time since the last call."""

    def __init__(self):
        self.last = self.read()

    @staticmethod
    def read():
        try:
            with open("/proc/stat") as f:
                parts = f.readline().split()
        except OSError:
            return None
        if not parts or parts[0] != "cpu":
            return None
        values = [int(x) for x in parts[1:]]
        # user nice system idle iowait irq softirq steal guest guest_nice; guest time is already
        # counted in user, so the total stops at steal.
        values += [0] * (8 - len(values))
        return values[:8]

    def sample(self):
        now = self.read()
        if now is None or self.last is None:
            self.last = now
            return None, None
        delta = [b - a for a, b in zip(self.last, now)]
        self.last = now
        total = sum(delta)
        if total <= 0:
            return None, None
        return 100.0 * delta[7] / total, 100.0 * delta[4] / total


def number(text):
    text = text.strip()
    if not text or text.startswith("["):  # [N/A], [Not Supported]
        return None
    try:
        return int(text, 16) if text.lower().startswith("0x") else float(text)
    except ValueError:
        return None


def write_live(path, values):
    tmp = path + ".tmp"
    parts = ["t_unix=%.3f" % values["t_unix"]]
    for key, value in values.items():
        if key == "t_unix" or value is None:
            continue
        parts.append("%s=0x%x" % (key, int(value)) if key == "throttle" else "%s=%g" % (key, value))
    with open(tmp, "w") as f:
        f.write(" ".join(parts) + "\n")
    os.replace(tmp, path)  # readers never see a half-written file


def main():
    ap = argparse.ArgumentParser(description="GPU and VM numbers for StarFrameTrace's overlay and session files.")
    ap.add_argument("--logs-dir", required=True, help="StarRupture/Binaries/Win64/ModLoader/Logs")
    ap.add_argument("--gpu", type=int, default=0)
    ap.add_argument("--interval-ms", type=int, default=500)
    ap.add_argument("--no-csv", action="store_true")
    args = ap.parse_args()

    if not os.path.isdir(args.logs_dir):
        sys.exit("No such folder: %s (it should be the game's ModLoader/Logs folder)" % args.logs_dir)
    live_path = os.path.join(args.logs_dir, LIVE_NAME)
    interval = max(100, args.interval_ms)

    smi = shutil.which("nvidia-smi")
    fields = probe_fields(smi, args.gpu) if smi else []
    if smi and fields:
        print("GPU %d: reading %s" % (args.gpu, ", ".join(f for _, f in fields)))
        missing = [k for k, _ in FIELDS if k not in dict(fields)]
        if missing:
            print("Not available from this driver: %s" % ", ".join(missing))
    elif smi:
        print("nvidia-smi answered none of the GPU fields; writing steal time and I/O wait only.")
    else:
        print("nvidia-smi not found; writing steal time and I/O wait only.")

    cpu = CpuStat()
    keys = ["t_unix"] + [k for k, _ in fields] + ["steal", "iowait"]
    csv = None
    if not args.no_csv:
        stamp = dt.datetime.now(dt.timezone.utc).strftime("%Y.%m.%d-%H.%M.%S")
        csv_path = os.path.join(args.logs_dir, "FrameTraceGpu-%s.csv" % stamp)
        csv = open(csv_path, "w", buffering=1)
        csv.write(",".join(keys) + "\n")
        print("CSV log: %s" % csv_path)
    print("Live file: %s. Ctrl+C to stop." % live_path)

    process = None
    stop = {"now": False}

    def on_signal(signum, frame):
        stop["now"] = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    def emit(gpu_values):
        steal, iowait = cpu.sample()
        values = {"t_unix": time.time()}
        values.update(gpu_values)
        values["steal"] = steal
        values["iowait"] = iowait
        write_live(live_path, values)
        if csv:
            def cell(key):
                value = values.get(key)
                if value is None:
                    return ""
                if key == "t_unix":
                    return "%.3f" % value
                return "0x%x" % int(value) if key == "throttle" else "%g" % value
            csv.write(",".join(cell(k) for k in keys) + "\n")

    try:
        if fields:
            # One long-running nvidia-smi that prints a line per interval, rather than a new
            # process every half second.
            process = subprocess.Popen(
                [smi, "--query-gpu=" + ",".join(f for _, f in fields), "--format=csv,noheader,nounits",
                 "-i", str(args.gpu), "-lms", str(interval)],
                stdout=subprocess.PIPE, text=True, bufsize=1)
            for line in process.stdout:
                if stop["now"]:
                    break
                cells = line.rstrip("\n").split(",")
                if len(cells) != len(fields):
                    continue
                emit({key: number(cell) for (key, _), cell in zip(fields, cells)})
        else:
            while not stop["now"]:
                emit({})
                time.sleep(interval / 1000.0)
    finally:
        if process and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
        if csv:
            csv.close()
        try:
            os.remove(live_path)
        except OSError:
            pass
        print("Stopped.")


if __name__ == "__main__":
    main()
