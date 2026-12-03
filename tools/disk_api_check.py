#!/usr/bin/env python3
"""The shared disk operations of a board's web API, in whatever state the
machine is (setup, running, paused): esp32emu TODO 1.

    disk_api_check.py <board address> [--upload-mb N] [--new] [--unavailable BYTES ...]
                      [--state setup|running|paused]

- GET /api/info, /api/status and /api/disks: each reply parses as JSON and
  has its fields; the status lists the drives /api/info names.
- An empty drive: ejecting it answers 200 (409 while paused), a name that
  isn't on the card is refused (400 or 422), and the status still parses.
- --new: POST /api/new for every size /api/info offers (each disk listed
  at its size, then deleted); --unavailable: sizes it must refuse with 409
  and the reason /api/info gives.
- --upload-mb: an image of random bytes uploaded (by curl, apart from the
  polls: in this process the upload held them up) while /api/status,
  /api/info and /api/disks are polled every 0.2 s (every reply must parse;
  the median and slowest answer printed), downloaded back and compared,
  then deleted.
- --state: the machine state /api/status must report.

Only files this script makes are deleted (zzapi*). Exit status 0 when every
check passed.
"""
import argparse
import http.client
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import threading
import time

FAILS = []


def check(ok, what):
    print(("ok    " if ok else "FAIL  ") + what, flush=True)
    if not ok:
        FAILS.append(what)
    return ok


def request(host, method, path, body=None, timeout=60):
    c = http.client.HTTPConnection(host, timeout=timeout)
    c.request(method, path, body=body, headers={"Content-Length": str(len(body))} if body is not None else {})
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data


def get_json(host, path):
    status, data = request(host, "GET", path)
    try:
        return status, json.loads(data)
    except ValueError:
        return status, None


def basics(host, want_state):
    s, info = get_json(host, "/api/info")
    check(s == 200 and info is not None, f"/api/info parses ({s})")
    if info is None:
        return None, None
    d = info.get("disks", {})
    check(all(k in info for k in ("name", "board")) and all(k in d for k in ("drives", "extensions", "sizes",
                                                                              "can_create", "max_upload")),
          "/api/info has its fields")
    sizes = [x["bytes"] for x in d.get("sizes", [])]
    print(f"      {info['name']} on the {info['board']}: drives {d['drives']}, can_create {d['can_create']}, "
          f"sizes {sizes}, create_unavailable {d.get('create_unavailable')!r}")
    s, st = get_json(host, "/api/status")
    check(s == 200 and st is not None, f"/api/status parses ({s})")
    if st is None:
        return info, None
    state = st["machine"]["state"]
    check(len(st.get("drives", [])) == len(d["drives"]), f"/api/status lists the {len(d['drives'])} drives")
    if want_state:
        check(state == want_state, f"the machine is {want_state} ({state})")
    s, ls = get_json(host, "/api/disks")
    check(s == 200 and ls is not None and "disks" in ls, f"/api/disks parses ({s})")
    return info, st


def empty_drive(host, info, st):
    drives = st["drives"]
    empty = [i for i, x in enumerate(drives) if not x.get("name")]
    if not empty:
        print("      (no empty drive)")
        return
    n = empty[-1] + 1
    paused = st["machine"]["state"] == "paused"
    s, _ = request(host, "DELETE", f"/api/drive/{n}")
    check(s == (409 if paused else 200), f"eject the empty drive {drives[n - 1]['label']}: {s}")
    ext = info["disks"]["extensions"][0]
    s, _ = request(host, "PUT", f"/api/drive/{n}", body=f"zzapi-missing{ext}".encode())
    check(s in ((409,) if paused else (400, 422)), f"insert a name that isn't on the card: {s}")
    s, st2 = get_json(host, "/api/status")
    check(s == 200 and st2 is not None and not st2["drives"][n - 1].get("name"),
          "the status parses, the drive still empty")


def blanks(host, info, unavailable, create):
    d = info["disks"]
    for size in [x["bytes"] for x in d["sizes"]] if create else []:
        s, body = request(host, "POST", f"/api/new?size={size}", body=b"", timeout=300)
        name = body.decode(errors="replace").strip()
        if not check(s == 201, f"POST /api/new?size={size}: {s} {name}"):
            continue
        s, ls = get_json(host, "/api/disks")
        made = [x for x in (ls or {}).get("disks", []) if x["name"] == name]
        check(len(made) == 1 and made[0]["size"] >= size * 0.9, f"  {name} listed, {made[0]['size'] if made else '-'} bytes")
        s, _ = request(host, "DELETE", f"/disks/{name}")
        check(s == 200, f"  {name} deleted: {s}")
    for size in unavailable:
        s, body = request(host, "POST", f"/api/new?size={size}", body=b"")
        reason = body.decode(errors="replace").strip()
        check(s == 409 and reason == d.get("create_unavailable"), f"POST /api/new?size={size} refused: {s} {reason!r}")


def curl(args, out="/dev/null"):
    """A transfer through curl, apart from this process: its polls run meanwhile
    (in-process, the upload held them up for its whole length)"""
    r = subprocess.run(["curl", "-s", "-S", "-o", out, "-w", "%{http_code}", "-m", "1800"] + args,
                       capture_output=True, text=True)
    return int(r.stdout or 0)


def upload_polled(host, info, mb):
    ext = info["disks"]["extensions"][0]
    name = f"zzapi{random.randrange(10000):04d}{ext}"
    work = tempfile.mkdtemp(prefix="zzapi")
    up, down = os.path.join(work, "up"), os.path.join(work, "down")
    with open(up, "wb") as f:
        f.write(os.urandom(mb * 1024 * 1024))
    stop = threading.Event()
    counts = {"replies": 0, "bad": 0, "errors": 0, "status": [], "lat": []}

    def poll():
        paths = ["/api/status", "/api/info", "/api/disks"]
        i = 0
        while not stop.is_set():
            try:
                t1 = time.time()
                s, j = get_json(host, paths[i % 3])
                counts["lat"].append((time.time() - t1, paths[i % 3]))
                counts["replies"] += 1
                if s != 200 or j is None:
                    counts["bad"] += 1
                    counts["status"].append(s)
            except OSError:
                counts["errors"] += 1
            i += 1
            time.sleep(0.2)

    t = threading.Thread(target=poll)
    t.start()
    t0 = time.time()
    s = curl(["-T", up, f"http://{host}/disks/{name}"])
    secs = time.time() - t0
    stop.set()
    t.join()
    check(s in (200, 201), f"upload {name} ({mb} MB) while polling: {s}, {secs:.1f} s ({mb / secs:.2f} MB/s)")
    check(counts["bad"] == 0 and counts["errors"] == 0,
          f"  {counts['replies']} polled replies during it, {counts['bad']} not JSON or not 200 "
          f"{sorted(set(counts['status']))}, {counts['errors']} connection errors")
    if counts["lat"]:
        slow = max(counts["lat"])
        print(f"      polls answered in {sorted(x for x, _ in counts['lat'])[len(counts['lat']) // 2]:.2f} s "
              f"(median), the slowest {slow[0]:.1f} s ({slow[1]})")
    s = curl([f"http://{host}/disks/{name}"], down)
    same = s == 200 and os.path.exists(down) and open(down, "rb").read() == open(up, "rb").read()
    check(same, f"  downloaded back the same ({os.path.getsize(down) if os.path.exists(down) else 0} bytes)")
    s, _ = request(host, "DELETE", f"/disks/{name}")
    check(s == 200, f"  deleted: {s}")
    shutil.rmtree(work)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("--state")
    p.add_argument("--new", action="store_true")
    p.add_argument("--unavailable", type=int, nargs="*", default=[])
    p.add_argument("--upload-mb", type=int, default=0)
    a = p.parse_args()
    info, st = basics(a.host, a.state)
    if info is None or st is None:
        return 1
    empty_drive(a.host, info, st)
    if a.new or a.unavailable:
        blanks(a.host, info, a.unavailable, a.new)
    if a.upload_mb:
        upload_polled(a.host, info, a.upload_mb)
    basics(a.host, a.state)
    print(f"{len(FAILS)} failed" if FAILS else "all passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
