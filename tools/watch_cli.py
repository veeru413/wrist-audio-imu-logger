"""Talk to an AudioIMU_Logger watch over USB (no SD card reader needed).

  python watch_cli.py COM7 status
  python watch_cli.py COM7 time-sync            # set the watch clock to this laptop's time
  python watch_cli.py COM7 cmd "side L"          # any console command (side, pid, gain, start, stop, mark ...)
  python watch_cli.py COM7 ls
  python watch_cli.py COM7 pull OUT_DIR [--match P001_S01]   # download session files (verifies CRC)

Pulling over USB is meant for the internal TEST storage (no SD). With an SD card, just copy the
BIWATCH folder from the card with a card reader -- much faster.
"""
import argparse, base64, binascii, datetime, os, sys, time, zlib
import serial
from _port import open_noreset


def open_port(port):
    s = open_noreset(port)
    time.sleep(0.2)
    s.reset_input_buffer()
    return s


def command(s, line, wait=1.5, until=None):
    s.write((line + "\n").encode())
    out, t0 = [], time.time()
    buf = b""
    while time.time() - t0 < wait:
        buf += s.read(4096)
        while b"\n" in buf:
            ln, buf = buf.split(b"\n", 1)
            ln = ln.decode("utf-8", "replace").rstrip("\r")
            out.append(ln)
            if until and ln.startswith(until):
                return out
    return out


def ls(s, path=None):
    lines = command(s, "ls" + (" " + path if path else ""), wait=10, until="#LSEND")
    files = []
    for ln in lines:
        if ln.startswith("F "):
            p, size = ln[2:].rsplit(" ", 1)
            files.append((p, int(size)))
    return files, lines


def _stream(s, path, offset, data):
    """One `get path offset` pass. Appends good lines to data; stops at the first gap.
    Returns (size, crc, complete)."""
    s.reset_input_buffer()
    s.write((f"get {path} {offset}\n").encode())
    size = crc = None
    buf, t0, broken = b"", time.time(), False
    while True:
        chunk = s.read(65536)
        if not chunk and time.time() - t0 > 20:
            return size, crc, False
        if chunk:
            t0 = time.time()
        buf += chunk
        while b"\n" in buf:
            ln, buf = buf.split(b"\n", 1)
            ln = ln.strip()
            if ln.startswith(b"#BEGIN"):
                _, sz, c = ln.split()
                size, crc = int(sz), int(c, 16)
            elif ln.startswith(b"#ERR"):
                raise RuntimeError(ln.decode())
            elif ln.startswith(b"#END"):
                return size, crc, not broken and len(data) == size
            elif ln.startswith(b"@") and size is not None and not broken:
                try:
                    off, b64 = ln[1:].split(b" ", 1)
                    chunk_bytes = base64.b64decode(b64, validate=True)
                except (ValueError, binascii.Error):
                    broken = True          # damaged line: resume from here on the next pass
                    continue
                if int(off) != len(data):
                    broken = True          # a line went missing
                    continue
                data += chunk_bytes


def get(s, path, dest, tries=20):
    data = bytearray()
    for _ in range(tries):
        size, crc, complete = _stream(s, path, len(data), data)
        if complete:
            if zlib.crc32(data) & 0xFFFFFFFF != crc:
                raise RuntimeError(f"{path}: CRC mismatch")
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, "wb") as f:
                f.write(data)
            return len(data)
        time.sleep(0.3)
    raise RuntimeError(f"{path}: gave up after {tries} resumes at {len(data)} bytes")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("action", choices=["status", "time-sync", "cmd", "ls", "pull"])
    ap.add_argument("arg", nargs="?")
    ap.add_argument("--match", default="")
    a = ap.parse_args()
    s = open_port(a.port)
    if a.action == "status":
        print("\n".join(command(s, "status", until="STATUS")))
    elif a.action == "time-sync":
        now = datetime.datetime.now()
        print("\n".join(command(s, "time " + now.strftime("%Y-%m-%d %H:%M:%S"), until="OK")))
    elif a.action == "cmd":
        print("\n".join(command(s, a.arg, wait=3)))
    elif a.action == "ls":
        print("\n".join(ls(s, a.arg)[1]))
    elif a.action == "pull":
        out = a.arg or "pulled"
        files, _ = ls(s)
        files = [f for f in files if "/BIWATCH/" in f[0] and a.match in f[0]]
        total = 0
        for p, size in files:
            rel = p.split("/BIWATCH/", 1)[1]
            dest = os.path.join(out, "BIWATCH", *rel.split("/"))
            t0 = time.time()
            n = get(s, p, dest)
            total += n
            print(f"{rel:60s} {n/1e6:8.2f} MB  {n/1e3/max(time.time()-t0,1e-3):7.0f} kB/s  CRC ok")
        print(f"{len(files)} files, {total/1e6:.1f} MB -> {os.path.abspath(out)}")
    s.close()


if __name__ == "__main__":
    main()
