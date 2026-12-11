"""Capture the watch's USB serial output for N seconds (optionally reset first, optionally send commands).
Usage: python serial_log.py COM7 [seconds] [--reset] [--cmd "status" --cmd "start" ...]"""
import sys, time, argparse, serial
from _port import open_noreset
ap = argparse.ArgumentParser()
ap.add_argument("port"); ap.add_argument("seconds", nargs="?", type=float, default=8)
ap.add_argument("--reset", action="store_true"); ap.add_argument("--cmd", action="append", default=[])
ap.add_argument("--gap", type=float, default=1.0, help="seconds between commands")
a = ap.parse_args()
s = open_noreset(a.port, 0.1)
if a.reset:
    s.dtr = False; s.rts = True; time.sleep(0.1); s.rts = False; time.sleep(0.05)
t0 = time.time(); cmds = list(a.cmd); next_cmd = t0 + (3.5 if a.reset else 0.5)
while time.time() - t0 < a.seconds:
    if cmds and time.time() >= next_cmd:
        c = cmds.pop(0); s.write((c + "\n").encode()); print(f">>> {c}", flush=True); next_cmd = time.time() + a.gap
    d = s.read(4096)
    if d: sys.stdout.write(d.decode("utf-8", "replace")); sys.stdout.flush()
s.close()
