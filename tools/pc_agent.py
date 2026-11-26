#!/usr/bin/env python3
"""PC agent for the ESP Tracker "PC" app.

Sends one status line per second to the board's USB Serial/JTAG port:
    PC {"cpu":12,"ram":43,"ramgb":13.7,"ramtot":31.9,"gpu":5,"gtemp":48,"vram":22,"ctemp":55,"disk":61,"up":120.5,"dn":3400,"host":"PC-NAME"}
cpu/ram/gpu/vram/disk are percent, gtemp/ctemp degrees C, up/dn KB/s. Missing values are simply left out.

Needs:  pip install psutil pyserial
Optional: nvidia-smi on the PATH (GPU load, temperature, VRAM), LibreHardwareMonitor with its remote web server
          (Options -> Remote Web Server, default http://localhost:8085/data.json) for the CPU temperature.

Usage:  python tools/pc_agent.py            # auto-detects the board (USB VID:PID 303A:1001)
        python tools/pc_agent.py --port COM4
        python tools/pc_agent.py --dry-run  # print the lines instead of writing them (no board needed)
"""
import argparse
import json
import socket
import subprocess
import sys
import time
import urllib.request

import psutil

VID, PID = 0x303A, 0x1001  # ESP32-S3 USB Serial/JTAG
LHM_URL = "http://localhost:8085/data.json"


def find_port():
    from serial.tools import list_ports
    for p in list_ports.comports():
        if p.vid == VID and p.pid == PID:
            return p.device
    return None


def open_port(name):
    """Open without toggling DTR/RTS: on this board those lines can reset the chip."""
    import serial
    ser = serial.Serial()
    ser.port = name
    ser.baudrate = 115200
    ser.timeout = 0.2
    ser.write_timeout = 1.0
    ser.dtr = False
    ser.rts = False
    ser.open()
    return ser


def _num(field):
    """Float of one nvidia-smi CSV field; None for '[N/A]', '[Not Supported]' or garbage."""
    try:
        return float(field.strip())
    except ValueError:
        return None


def gpu_stats():
    """GPU load %, temperature C, VRAM used % via nvidia-smi (None when not available).
    Each field is parsed on its own so one '[N/A]' does not drop the others. With several GPUs the busiest one
    is reported (highest load, with its own temperature and VRAM)."""
    try:
        out = subprocess.run(
            ["nvidia-smi", "--query-gpu=utilization.gpu,temperature.gpu,memory.used,memory.total",
             "--format=csv,noheader,nounits"],
            capture_output=True, text=True, timeout=2, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except (OSError, subprocess.SubprocessError):
        return None
    if out.returncode != 0:
        return None
    best = None
    for line in out.stdout.strip().splitlines():
        f = [_num(x) for x in line.split(",")]
        if len(f) != 4:
            continue
        load, temp, used, total = f
        vram = int(used * 100 / total) if used is not None and total else None
        row = (int(load) if load is not None else None, int(temp) if temp is not None else None, vram)
        if best is None or (row[0] or 0) > (best[0] or 0):
            best = row
    return best


def lhm_cpu_temp():
    """CPU package temperature from LibreHardwareMonitor's JSON, None when unreachable."""
    try:
        with urllib.request.urlopen(LHM_URL, timeout=0.5) as r:
            data = json.load(r)
    except Exception:
        return None
    best = []

    def walk(node, path):
        name = node.get("Text", "")
        p = path + [name]
        val = node.get("Value", "")
        if val.endswith("°C") and any(k in " ".join(p).lower() for k in ("cpu package", "cpu (tctl", "tdie", "core (tctl", "cpu total")):
            try:
                best.append(float(val.replace("°C", "").replace(",", ".").strip()))
            except ValueError:
                pass
        for c in node.get("Children", []):
            walk(c, p)

    walk(data, [])
    return int(round(best[0])) if best else None


class Sampler:
    def __init__(self):
        self.host = socket.gethostname()[:20]
        self.net = psutil.net_io_counters()
        self.t = time.time()
        self.disk = psutil.disk_usage("C:\\" if sys.platform == "win32" else "/")
        psutil.cpu_percent(None)  # prime
        self.tick = 0
        self.gpu = None
        self.ctemp = None

    def sample(self):
        now = time.time()
        net = psutil.net_io_counters()
        dt = max(now - self.t, 0.001)
        up = (net.bytes_sent - self.net.bytes_sent) / 1024.0 / dt
        dn = (net.bytes_recv - self.net.bytes_recv) / 1024.0 / dt
        self.net, self.t = net, now
        vm = psutil.virtual_memory()
        d = {"cpu": int(round(psutil.cpu_percent(None))), "ram": int(round(vm.percent)),
             "ramgb": round(vm.used / 2**30, 1), "ramtot": round(vm.total / 2**30, 1),
             "up": round(up, 1), "dn": round(dn, 1), "host": self.host}
        if self.tick % 30 == 0:  # disk usage changes slowly
            self.disk = psutil.disk_usage("C:\\" if sys.platform == "win32" else "/")
        d["disk"] = int(round(self.disk.percent))
        if self.tick % 2 == 0:  # nvidia-smi / LHM are comparatively slow: every other second
            self.gpu = gpu_stats()
            self.ctemp = lhm_cpu_temp()
        if self.gpu:
            for key, val in zip(("gpu", "gtemp", "vram"), self.gpu):
                if val is not None:
                    d[key] = val
        if self.ctemp is not None:
            d["ctemp"] = self.ctemp
        self.tick += 1
        return "PC " + json.dumps(d, separators=(",", ":"), ensure_ascii=True)


def main():
    ap = argparse.ArgumentParser(description="Stream PC stats to the ESP Tracker board over USB")
    ap.add_argument("--port", help="serial port (default: auto-detect VID:PID 303A:1001)")
    ap.add_argument("--dry-run", action="store_true", help="print the lines instead of writing them to a port")
    ap.add_argument("--count", type=int, default=0, help="stop after N lines (0 = forever; handy with --dry-run)")
    args = ap.parse_args()

    s = Sampler()
    ser = None
    sent = 0
    last_status = ""

    def status(msg):
        nonlocal last_status
        if msg != last_status:
            print(msg, flush=True)
            last_status = msg

    try:
        while True:
            t0 = time.time()
            line = s.sample()
            if args.dry_run:
                print(line, flush=True)
            else:
                if ser is None:
                    port = args.port or find_port()
                    if port:
                        try:
                            ser = open_port(port)
                            status(f"connected to {port}")
                        except Exception as e:  # busy (monitor open?) or unplugged in between
                            status(f"cannot open {port}: {e}")
                            ser = None
                    else:
                        status("board not found, waiting for the USB cable...")
                if ser is not None:
                    try:
                        ser.write((line + "\n").encode("ascii"))
                    except Exception:
                        status("port lost, reconnecting...")
                        try:
                            ser.close()
                        except Exception:
                            pass
                        ser = None
            sent += 1
            if args.count and sent >= args.count:
                break
            time.sleep(max(0.0, 1.0 - (time.time() - t0)))
    except KeyboardInterrupt:
        print("bye")
    finally:
        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass


if __name__ == "__main__":
    main()
