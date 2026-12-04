#!/usr/bin/env python3
"""SD reliability under load (esp32emu TODO 1): repeated boots of a board,
each with the machine started, a disk-heavy load typed into it and uploads
and downloads through the web page meanwhile, the board's memory polled.

    sd_soak.py --board matouch|tab5 --port PORT --host ADDRESS
               [--boots N] [--minutes M] [--start "t X Y"] [--settle S]
               [--type "LINE"]... [--before "CMD"]... [--stop "CMD"]...
               [--upload-mb N] [--log FILE] [--console FILE]

Each boot: the board restarted (the MaTouch by opening its UART, which
pulses its reset; the Tab5 by esptool's watchdog reset), its reset reason
and memory read from /api/status at the setup screen, --start touched, the
machine given --settle seconds, each --type line sent as the console's T
(text, \\n for Enter), each --before command (console lines, e.g. "h 1"
to start a measurement build's heap trace), then for --minutes: /api/status every second (the
internal and internal DMA heap's free and lowest, the uptime: a drop is an
unexpected restart) and, back to back, an image of --upload-mb random bytes
uploaded, downloaded back, compared and deleted. Then each --stop command
(console lines, e.g. "K 1d 1" for Ctrl held) and the next boot. A JSON
line per boot to --log and a table at the end; --console keeps everything
the console printed (e.g. the heap trace's "h 0").

The console stays open through a boot: on the MaTouch opening it restarts
the board. Only files this script makes (zzsoak*) are deleted.
"""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu_console as ec  # noqa: E402

ESPTOOL_ENV = "bash -c '. ~/.espressif/tools/activate_idf_v5.5.6.sh >/dev/null 2>&1; python -m esptool " \
              "--chip esp32p4 -p {port} --after watchdog_reset read_mac >/dev/null 2>&1'"


def status(host, timeout=3):
    try:
        return json.load(urllib.request.urlopen(f"http://{host}/api/status", timeout=timeout))
    except Exception:
        return None


CONSOLE = []        # everything the console printed, with --console


def drain(port, secs, sink=None):
    end = time.time() + secs
    while time.time() < end:
        data = port.read(65536)
        if data:
            CONSOLE.append(data)
            if sink is not None:
                sink.append(data)


def wait_state(port, host, want, secs):
    end = time.time() + secs
    while time.time() < end:
        st = status(host)
        if st and st["machine"]["state"] == want:
            return st
        drain(port, 1)
    return None


def curl(args, out="/dev/null"):
    r = subprocess.run(["curl", "-s", "-S", "-o", out, "-w", "%{http_code}", "-m", "900"] + args,
                       capture_output=True, text=True)
    return int(r.stdout or 0)


def transfers(host, mb, ext, stop, result):
    work = tempfile.mkdtemp(prefix="zzsoak")
    up, down = os.path.join(work, "up"), os.path.join(work, "down")
    while not stop.is_set():
        name = f"zzsoak{random.randrange(10000):04d}{ext}"
        data = os.urandom(mb * 1024 * 1024)
        with open(up, "wb") as f:
            f.write(data)
        t0 = time.time()
        s1 = curl(["-T", up, f"http://{host}/disks/{name}"])
        t1 = time.time()
        s2 = curl([f"http://{host}/disks/{name}"], down) if s1 in (200, 201) else 0
        t2 = time.time()
        same = s2 == 200 and open(down, "rb").read() == data
        s3 = curl(["-X", "DELETE", f"http://{host}/disks/{name}"]) if s1 in (200, 201) else 0
        result["ok" if same and s3 == 200 else "failed"] += 1
        if not same:
            result["errors"].append(f"{name}: upload {s1}, download {s2}, delete {s3}")
        result["up_s"].append(t1 - t0)
        result["down_s"].append(t2 - t1)
    for f in (up, down):
        if os.path.exists(f):
            os.remove(f)
    os.rmdir(work)


def reboot(board, port_name, port):
    if port is not None:
        port.close()
    if board == "tab5":
        subprocess.run(ESPTOOL_ENV.format(port=port_name), shell=True)
        time.sleep(3)
    return ec.open_port(port_name)      # (on the MaTouch the open restarts it)


def one_boot(a, n, port):
    rec = {"boot": n, "board": a.board}
    boot_log = []
    st = None
    end = time.time() + 90
    while time.time() < end and not (st and st["machine"]["state"] == "setup"):
        drain(port, 1, boot_log)
        st = status(a.host)
    if st is None:
        rec["error"] = "no answer after the restart"
        return rec
    b = st["board"]
    rec.update(reset=b.get("reset_reason"), uptime0=b["uptime"], setup_internal_free=b["internal_free"],
               setup_dma_free=b.get("dma_free"))
    text = b"".join(boot_log).decode(errors="replace")
    for line in text.splitlines():
        if "reset reason" in line:
            rec["reset_log"] = line.split("reset reason:")[-1].strip()
    port.write((a.start + "\n").encode())
    if not wait_state(port, a.host, "running", 60):
        rec["error"] = "didn't start"
        return rec
    drain(port, a.settle)
    for line in a.type:
        port.write(("T " + line + "\n").encode())
        drain(port, 2)
    drain(port, 10)
    for cmd in a.before:
        port.write((cmd + "\n").encode())
        drain(port, 1)

    result = {"ok": 0, "failed": 0, "errors": [], "up_s": [], "down_s": []}
    stop = threading.Event()
    ext = a.ext
    t = threading.Thread(target=transfers, args=(a.host, a.upload_mb, ext, stop, result))
    if a.upload_mb:
        t.start()
    lows = {"internal_free": 1 << 30, "dma_free": 1 << 30, "internal_largest": 1 << 30, "dma_largest": 1 << 30}
    last_up, restarts, polls, missed = None, 0, 0, 0
    end = time.time() + a.minutes * 60
    while time.time() < end:
        st = status(a.host)
        polls += 1
        if st is None:
            missed += 1
        else:
            b = st["board"]
            for k in lows:
                if b.get(k) is not None:
                    lows[k] = min(lows[k], b[k])
            if last_up is not None and b["uptime"] < last_up:
                restarts += 1
            last_up = b["uptime"]
            rec["internal_min"] = b["internal_min"]
            rec["dma_min"] = b.get("dma_min")
            rec["reset_after"] = b.get("reset_reason")
        drain(port, 1)
    stop.set()
    if a.upload_mb:
        t.join()
    for cmd in a.stop:
        port.write((cmd + "\n").encode())
        drain(port, 1)
    drain(port, 5)
    rec.update({k + "_low": (v if v < 1 << 30 else None) for k, v in lows.items()})
    rec.update(restarts=restarts, polls=polls, missed=missed, transfers_ok=result["ok"],
               transfers_failed=result["failed"], errors=result["errors"][:5],
               up_mb_s=round(a.upload_mb * len(result["up_s"]) / sum(result["up_s"]), 2) if result["up_s"] else None,
               down_mb_s=round(a.upload_mb * len(result["down_s"]) / sum(result["down_s"]), 2) if result["down_s"] else None,
               state=st["machine"]["state"] if st else None)
    return rec


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--board", choices=("matouch", "tab5"), required=True)
    p.add_argument("--port", required=True)
    p.add_argument("--host", required=True)
    p.add_argument("--boots", type=int, default=3)
    p.add_argument("--minutes", type=float, default=3)
    p.add_argument("--start", default="t 850 532")
    p.add_argument("--settle", type=float, default=40)
    p.add_argument("--type", action="append", default=[])
    p.add_argument("--before", action="append", default=[])
    p.add_argument("--stop", action="append", default=[])
    p.add_argument("--upload-mb", type=int, default=2)
    p.add_argument("--ext", default=".img", help="the uploads' extension (one the machine lists)")
    p.add_argument("--log")
    p.add_argument("--console")
    a = p.parse_args()
    recs = []
    port = None
    for n in range(1, a.boots + 1):
        port = reboot(a.board, a.port, port)
        rec = one_boot(a, n, port)
        recs.append(rec)
        print(json.dumps(rec), flush=True)
        if a.log:
            with open(a.log, "a") as f:
                f.write(json.dumps(rec) + "\n")
    if port is not None:
        port.close()
    if a.console:
        with open(a.console, "wb") as f:
            f.write(b"".join(CONSOLE))
    print(f"\n{'boot':>4} {'reset':>16} {'restarts':>8} {'xfer ok':>7} {'failed':>6} {'int low':>8} "
          f"{'int min':>8} {'dma low':>8} {'dma min':>8} {'up MB/s':>7} {'dn MB/s':>7}")
    for r in recs:
        print(f"{r['boot']:>4} {str(r.get('reset') or r.get('reset_log')):>16} {r.get('restarts', '-'):>8} "
              f"{r.get('transfers_ok', '-'):>7} {r.get('transfers_failed', '-'):>6} "
              f"{str(r.get('internal_free_low')):>8} {str(r.get('internal_min')):>8} "
              f"{str(r.get('dma_free_low')):>8} {str(r.get('dma_min')):>8} "
              f"{str(r.get('up_mb_s')):>7} {str(r.get('down_mb_s')):>7}" + (f"  {r['error']}" if 'error' in r else ""))
    bad = sum(1 for r in recs if 'error' in r or r.get('restarts') or r.get('transfers_failed'))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
