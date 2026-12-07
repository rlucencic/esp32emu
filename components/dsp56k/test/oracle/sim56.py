#!/usr/bin/env python3
"""sim56.py -- headless DSP56001 test oracle.

Assembles small DSP56000 programs with Motorola's ASM56000 3.1 and runs them in
Motorola's SIM56000 3.2 (DSP56001 model, Rev C instruction set), both MS-DOS
programs run under DOSBox 0.74 with a dummy SDL video driver.  Returns the
final register/memory state per test case as JSON.

USAGE
  python3 sim56.py cases.json [-o results.json] [-j JOBS] [--hex] [--keep]
  python3 sim56.py --selftest            # manual-derived sanity cases
  cat cases.json | python3 sim56.py -    # read cases from stdin

  From Python:  import sim56; results = sim56.run_cases(list_of_case_dicts)

INPUT: a JSON list of cases (or {"cases": [...]}).  Each case is a dict:
  "source"     (required) DSP56000 assembly text.  Assembled after
               "org p:<org>".  Formatting convention: a line whose first token
               ends in ':' is a label ("loop:" or "loop: move x0,a"); every other
               line is indented automatically.  Set "raw_source": true to pass
               lines verbatim (Motorola rule: column 1 = label).
               DSP56000 has no INC/DEC/immediate ADD; labels must start with a
               letter.  "org x:..."/"dc" data is allowed; the oracle appends
               "org p:" + end marker, so code continues where P left off.
  "name"       optional string, echoed back.
  "org"        start address in P (default 0x100).  Execution starts here.
  "regs"       initial registers {name: value}.  Names: a b (56-bit), x y
               (48-bit), a2 a1 a0 b2 b1 b0 x1 x0 y1 y0, r0-r7 n0-n7 m0-m7,
               sr omr sp la lc ssh ssl, and bcr ipr (X:$FFFE/$FFFF).
               Defaults = simulator reset state: all 0, m0-m7=$FFFF, sr=$0300,
               omr=$02 (mode 2, DE=0), sp=0, bcr=$FFFF (15 wait states, only
               affects external-memory cycle counts).
  "stack"      [[ssh, ssl], ...] system stack levels 1..k; sp is then set to k
               unless "sp" is in regs.
  "mem"        [[space, addr, value_or_list], ...] initial memory (space x/y/p),
               applied after the program image is loaded.
  "dump"       [[space, start, count], ...] memory to read back (x/y/p/l).
  "dump_stack" true -> also return all 15 stack levels (as [ssh, ssl]).
  "max_cycles" clock-cycle limit (default 20000; status "timeout" if hit).
  "allow_asm_errors"  false (default): cases with assembler ERRORs other than
               pipeline-hazard errors ("... not available") are not simulated.
               true: simulate whatever the assembler emitted.
  Values may be ints (negatives are masked to the register width) or strings
  "$1f" / "0x1f" / "31".

OUTPUT: list (same order) of dicts:
  "name", "status": "ok" | "timeout" | "stopped" | "asm_error" | "hang" | "error"
  "asm":  {"errors": [...], "warnings": [...], "end": end-marker address,
           "image": [[space, addr, [words...]], ...]}   (the exact program
           words, so the emulator under test can load the same binary)
  "regs": {a2 a1 a0 b2 b1 b0 x1 x0 y1 y0 r0..r7 n0..n7 m0..m7 sr omr sp ssh ssl
           la lc pc, plus a b x y combined, pc_fetch, cycles, instructions}
           pc = address of the next instruction to execute (== asm.end when
           status is "ok"); pc_fetch = simulator's prefetch PC (normally pc+1).
           cycles = oscillator clocks (2 per instruction cycle) incl. 4 clocks
           of initial pipeline fill and any wait states; instructions = ictr.
  "io":   other registers in the simulator dump (bcr, ipr, port regs, ...)
  "mem":  [[space, start, [values...]], ...] mirroring "dump"
  "stack": [[ssh, ssl] for levels 1..15]   (only with dump_stack)
  "--hex" prints every number as a hex string instead of an int.

STOP RULE: the oracle appends "OrcEnd nop / nop / nop" after the user code and
stops when the simulator's prefetch PC reaches OrcEnd+1, i.e. every user
instruction has completed and the NOP at OrcEnd is in decode, not executed.

SPEED: each worker = one DOSBox; two launches per worker (assemble all, then
  one fresh SIM56000 process per case).  ~1.8 s fixed + ~22 ms/case per
  worker; 1000 random 8-instruction cases take ~5 s on 16 workers.  The
  simulator itself runs ~16k clocks/s, so long loops dominate.  Temporary DOS
  dirs go to ./work (or --workdir / SIM56_WORKDIR); --keep preserves them.

SETUP: setup_oracle.sh <folder> (beside this file in esp32emu) puts this
  file, DOSBox 0.74 (Ubuntu's packages unpacked: no root) and Motorola's
  ASM56000.EXE, DSPLNK.EXE and SIM56000.EXE (bitsavers' DSPBIN_3.1
  dspbin.zip, BIN/) into a folder outside the repository: Motorola's
  programs and DOSBox stay out of it. Override locations with SIM56_DOSBOX,
  SIM56_LIBDIR, SIM56_TOOLS.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DOSBOX = os.environ.get("SIM56_DOSBOX", os.path.join(HERE, "dosbox/usr/bin/dosbox"))
LIBDIR = os.environ.get("SIM56_LIBDIR", os.path.join(HERE, "dosbox/usr/lib/x86_64-linux-gnu"))
TOOLS = os.environ.get("SIM56_TOOLS", os.path.join(HERE, "tools"))

END_LABEL = "OrcEnd"
HEADER_LINES = 2          # "page" + "org" lines before the user source
DEFAULT_MAX_CYCLES = 20000
SIM_CLOCKS_PER_SEC = 4000  # ~16k clocks/s measured per worker; 4x margin for the stall watchdog

# register name -> width in bits (what "change" accepts)
REG_WIDTH = {"a2": 8, "a1": 24, "a0": 24, "b2": 8, "b1": 24, "b0": 24,
             "x1": 24, "x0": 24, "y1": 24, "y0": 24,
             "sr": 16, "omr": 8, "sp": 6, "la": 16, "lc": 16,
             "ssh": 16, "ssl": 16, "bcr": 16, "ipr": 16}
for _i in range(8):
    for _p in "rnm":
        REG_WIDTH["%s%d" % (_p, _i)] = 16
SPLIT = {"a": (("a2", 8), ("a1", 24), ("a0", 24)), "b": (("b2", 8), ("b1", 24), ("b0", 24)),
         "x": (("x1", 24), ("x0", 24)), "y": (("y1", 24), ("y0", 24))}
CORE_REGS = (["a2", "a1", "a0", "b2", "b1", "b0", "x1", "x0", "y1", "y0"]
             + ["r%d" % i for i in range(8)] + ["n%d" % i for i in range(8)]
             + ["m%d" % i for i in range(8)]
             + ["sr", "omr", "sp", "ssh", "ssl", "la", "lc"])
# order in which registers are written: sr/omr first, stack regs handled separately
REG_ORDER = ["omr", "sr", "bcr", "ipr", "a2", "a1", "a0", "b2", "b1", "b0", "x1", "x0", "y1", "y0"] + \
            ["%s%d" % (p, i) for p in "rnm" for i in range(8)] + ["la", "lc"]
# assembler ERRORs that only flag pipeline hazards; the code is still emitted
HAZARD_RE = re.compile(r"not available", re.I)


class CaseError(ValueError):
    pass


def _num(v, what):
    if isinstance(v, bool):
        raise CaseError("%s: bad value %r" % (what, v))
    if isinstance(v, int):
        return v
    if isinstance(v, str):
        s = v.strip().lower()
        try:
            if s.startswith("$"):
                return int(s[1:], 16)
            if s.startswith("-$"):
                return -int(s[2:], 16)
            return int(s, 0)
        except ValueError:
            pass
    raise CaseError("%s: bad value %r" % (what, v))


def _space(s, allowed="xyp"):
    s = str(s).lower().rstrip(":")
    if len(s) != 1 or s not in allowed:
        raise CaseError("bad memory space %r" % (s,))
    return s


# ----------------------------------------------------------------------------
# file generation
# ----------------------------------------------------------------------------

LABEL_RE = re.compile(r"^\s*([A-Za-z][A-Za-z0-9_]*):(?:\s+(.*))?$")


def format_source(src, raw=False):
    out = []
    for line in src.replace("\r", "").split("\n"):
        if raw:
            out.append(line)
            continue
        s = line.strip()
        if not s:
            out.append("")
            continue
        m = LABEL_RE.match(s)
        if m:
            out.append(m.group(1) + ("  " + m.group(2) if m.group(2) else ""))
        else:
            out.append("        " + s)
    return out


def make_asm(case):
    org = _num(case.get("org", 0x100), "org") & 0xFFFF
    lines = ["        page 200,66", "        org p:$%04X" % org]
    assert len(lines) == HEADER_LINES
    lines += format_source(case["source"], case.get("raw_source", False))
    lines += ["        org p:", END_LABEL + "  nop", "        nop", "        nop"]
    return "\r\n".join(lines) + "\r\n"


def make_cmd(case, base, end):
    """SIM56000 macro.  Each line must stay < 80 chars; any error in a macro
    makes SIM56000 wait for keyboard input (we then kill it: status 'hang')."""
    org = _num(case.get("org", 0x100), "org") & 0xFFFF
    maxc = _num(case.get("max_cycles", DEFAULT_MAX_CYCLES), "max_cycles")
    c = ["log s %s -o" % base, "load %s" % base]
    for ent in case.get("mem", []):
        sp, addr, val = _space(ent[0]), _num(ent[1], "mem addr"), ent[2]
        vals = val if isinstance(val, list) else [val]
        for i, v in enumerate(vals):
            a = (addr + i) & 0xFFFF
            c.append("change %s:$%04x $%06x" % (sp, a, _num(v, "mem value") & 0xFFFFFF))
    regs = {}
    for k, v in case.get("regs", {}).items():
        k = k.lower()
        if k in SPLIT:
            n = _num(v, k)
            total = sum(w for _, w in SPLIT[k])
            n &= (1 << total) - 1
            shift = total
            for name, w in SPLIT[k]:
                shift -= w
                regs[name] = (n >> shift) & ((1 << w) - 1)
        elif k in REG_WIDTH:
            regs[k] = _num(v, k) & ((1 << REG_WIDTH[k]) - 1)
        else:
            raise CaseError("unknown register %r" % k)
    for k in REG_ORDER:
        if k in regs:
            c.append("change %s $%x" % (k, regs[k]))
    stack = case.get("stack", [])
    if len(stack) > 15:
        raise CaseError("stack has more than 15 levels")
    for lvl, ent in enumerate(stack, 1):
        c.append("change sp $%x" % lvl)
        c.append("change ssh $%x" % (_num(ent[0], "ssh") & 0xFFFF))
        c.append("change ssl $%x" % (_num(ent[1], "ssl") & 0xFFFF))
    if "sp" in regs or stack:
        sp = regs.get("sp", len(stack))
        c.append("change sp $%x" % sp)
    for k in ("ssh", "ssl"):      # explicit ssh/ssl write the slot at the final sp
        if k in regs:
            c.append("change %s $%x" % (k, regs[k]))
    c.append("break pc==$%x" % ((end + 1) & 0xFFFF))
    c.append("break cyc>=%d" % maxc)
    c.append("go $%x" % org)
    c.append("; orc-regs")
    c.append("display all")
    for i, ent in enumerate(case.get("dump", [])):
        sp, start, cnt = _space(ent[0], "xypl"), _num(ent[1], "dump start"), _num(ent[2], "dump count")
        if cnt <= 0:
            continue
        c.append("; orc-mem %d" % i)
        c.append("display %s:$%x..$%x" % (sp, start & 0xFFFF, (start + cnt - 1) & 0xFFFF))
    if case.get("dump_stack"):
        for lvl in range(1, 16):
            c.append("; orc-stk %d" % lvl)
            c.append("change sp $%x" % lvl)
            c.append("display ssh ssl")
    c += ["; orc-done", "log off", "quit"]
    for line in c:
        if len(line) > 78:
            raise CaseError("macro line too long: %r" % line)
    return "\r\n".join(c) + "\r\n"


# ----------------------------------------------------------------------------
# output parsing
# ----------------------------------------------------------------------------

ERR_RE = re.compile(r"^\*\*\*\*\s+(\d+)\s+\[[^\]]*\]:\s+(ERROR|WARNING)\s+---\s+(.*)$")
END_RE = re.compile(r"^\s*\d+\s+P:([0-9A-Fa-f]{4})\s+[0-9A-Fa-f]{6}\s+" + END_LABEL + r"\b")


def parse_listing(text):
    errors, warnings, end = [], [], None
    for line in text.splitlines():
        m = ERR_RE.match(line)
        if m:
            ln = int(m.group(1)) - HEADER_LINES
            msg = "line %d: %s" % (ln, m.group(3).strip())
            (errors if m.group(2) == "ERROR" else warnings).append(msg)
            continue
        m = END_RE.match(line)
        if m:
            end = int(m.group(1), 16)
    return errors, warnings, end


def parse_lod(text):
    image, cur = [], None
    for line in text.splitlines():
        t = line.split()
        if not t:
            continue
        if t[0].startswith("_"):
            cur = None
            if t[0] == "_DATA" and len(t) >= 3:
                cur = [t[1].lower(), int(t[2], 16), []]
                image.append(cur)
            elif t[0] == "_BLOCKDATA" and len(t) >= 5:
                image.append([t[1].lower(), int(t[2], 16), [int(t[4], 16)] * int(t[3], 16)])
            continue
        if cur is not None:
            cur[2].extend(int(w, 16) for w in t)
    return image


PAIR_RE = re.compile(r"([a-z][a-z0-9]*)=\s*\{?(\$?)([0-9a-fA-F]+)\}?")
NEXT_RE = re.compile(r"^P:\$([0-9a-fA-F]{4})\s+[0-9a-fA-F]{6}")
MEM_RE = re.compile(r"^([XYPL]):\$([0-9a-fA-F]{4})((?:\s+\{?\$[0-9a-fA-F]+\}?)+)\s*$")
VAL_RE = re.compile(r"\$([0-9a-fA-F]+)")


def parse_log(text, case, end):
    lines = text.lower().splitlines()
    sections, cur = {}, None
    for line in lines:
        if line.startswith("; orc-"):
            cur = line[6:].strip()
            sections[cur] = []
        elif cur is not None:
            sections[cur].append(line)
    if "done" not in sections or "regs" not in sections:
        return None
    regs, io, nextpc = {}, {}, None
    for line in sections["regs"]:
        if line.startswith("display"):
            continue
        m = NEXT_RE.match(line.upper()) if line.startswith("p:$") else None
        if m:
            nextpc = int(m.group(1), 16)
            continue
        for name, dollar, val in PAIR_RE.findall(line):
            regs[name] = int(val, 16 if dollar else 10)
    out = {k: regs[k] for k in CORE_REGS if k in regs}
    for k in ("a", "b", "x", "y"):
        if k in regs:
            out[k] = regs[k]
    out["pc"] = nextpc
    out["pc_fetch"] = regs.get("pc")
    out["cycles"] = regs.get("cyc")
    out["instructions"] = regs.get("ictr")
    known = set(out) | {"pc", "cyc", "ictr"}
    io = {k: v for k, v in regs.items() if k not in known and not k.startswith("cnt")}
    res = {"regs": out, "io": io}
    mems = []
    for i, ent in enumerate(case.get("dump", [])):
        sp, start, cnt = _space(ent[0], "xypl"), _num(ent[1], ""), _num(ent[2], "")
        got = {}
        for line in sections.get("mem %d" % i, []):
            m = MEM_RE.match(line.upper())
            if m and m.group(1).lower() == sp:
                a = int(m.group(2), 16)
                for j, v in enumerate(VAL_RE.findall(m.group(3))):
                    got[(a + j) & 0xFFFF] = int(v, 16)
        mems.append([sp, start, [got.get((start + j) & 0xFFFF) for j in range(max(cnt, 0))]])
    res["mem"] = mems
    if case.get("dump_stack"):
        stk = []
        for lvl in range(1, 16):
            d = {}
            for line in sections.get("stk %d" % lvl, []):
                for name, dollar, val in PAIR_RE.findall(line):
                    d[name] = int(val, 16 if dollar else 10)
            stk.append([d.get("ssh"), d.get("ssl")])
        res["stack"] = stk
    maxc = _num(case.get("max_cycles", DEFAULT_MAX_CYCLES), "")
    if nextpc == end:
        res["status"] = "ok"
    elif (out.get("cycles") or 0) >= maxc:
        res["status"] = "timeout"
    else:
        res["status"] = "stopped"
    return res


# ----------------------------------------------------------------------------
# DOSBox driver
# ----------------------------------------------------------------------------

CONF = """[sdl]
output=surface
[dosbox]
memsize=16
[cpu]
core=dynamic
cycles=fixed 1000000
[mixer]
nosound=true
[midi]
mpu401=none
mididevice=none
[speaker]
pcspeaker=false
tandy=off
disney=false
[sblaster]
sbtype=none
[gus]
gus=false
[autoexec]
mount c "{dir}"
c:
call RUN.BAT
exit
"""


def _launch(wdir, bat_lines, progress, stall_s):
    """Run RUN.BAT in DOSBox.  progress() returns a monotonically growing
    value; if it doesn't change for stall_s seconds DOSBox is killed.
    Returns True if DOSBox exited by itself."""
    with open(os.path.join(wdir, "RUN.BAT"), "w", newline="\r\n") as f:
        f.write("@echo off\n" + "\n".join(bat_lines) + "\n")
    with open(os.path.join(wdir, "dosbox.conf"), "w") as f:
        f.write(CONF.format(dir=wdir))
    env = dict(os.environ)
    env.update(SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", HOME=wdir,
               LD_LIBRARY_PATH=LIBDIR + (":" + env["LD_LIBRARY_PATH"] if env.get("LD_LIBRARY_PATH") else ""))
    p = subprocess.Popen([DOSBOX, "-conf", os.path.join(wdir, "dosbox.conf")], cwd=wdir, env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    last, t_last = progress(), time.monotonic()
    while p.poll() is None:
        time.sleep(0.05)
        cur = progress()
        if cur != last:
            last, t_last = cur, time.monotonic()
        elif time.monotonic() - t_last > stall_s:
            p.kill()
            p.wait()
            return False
    return True


def _count(wdir, ext):
    try:
        return sum(1 for n in os.listdir(wdir) if n.upper().endswith(ext))
    except OSError:
        return 0


def _read(path):
    try:
        with open(path, "r", encoding="latin-1") as f:
            return f.read()
    except OSError:
        return None


def _worker(items, results, wdir):
    """items: list of (global_index, case).  Fills results[global_index]."""
    for exe in ("ASM56000.EXE", "SIM56000.EXE"):
        shutil.copy(os.path.join(TOOLS, exe), os.path.join(wdir, exe))
    names = {}
    todo = []
    for gi, case in items:
        base = "K%05d" % len(names)
        names[gi] = base
        try:
            if not isinstance(case.get("source"), str):
                raise CaseError("missing 'source'")
            with open(os.path.join(wdir, base + ".ASM"), "w", newline="") as f:
                f.write(make_asm(case))
            make_cmd(case, base, 0)   # validate inputs early
            todo.append((gi, case))
        except (CaseError, TypeError, IndexError, KeyError, AttributeError) as e:
            results[gi] = {"name": case.get("name") if isinstance(case, dict) else None,
                           "status": "error", "error": str(e)}
    # phase 1: assemble everything
    def lst_missing(gi):
        return not os.path.exists(os.path.join(wdir, names[gi] + ".LST"))
    pending = list(todo)
    while pending:
        bat = ["ASM56000 -A -B%s.LOD -L%s.LST %s.ASM > NUL" % ((names[gi],) * 3) for gi, _ in pending]
        exited = _launch(wdir, bat, lambda: _count(wdir, ".LST"), 30)
        missing = [k for k, (gi, _) in enumerate(pending) if lst_missing(gi)]
        if not missing:
            break
        gi, case = pending[missing[0]]
        results[gi] = {"name": case.get("name"), "status": "error" if exited else "hang",
                       "error": "assembler produced no listing"}
        pending = [p for p in pending[missing[0] + 1:] if lst_missing(p[0])]
    simlist = []
    for gi, case in todo:
        if gi in results:
            continue
        base = names[gi]
        lst = _read(os.path.join(wdir, base + ".LST")) or ""
        lod = _read(os.path.join(wdir, base + ".LOD"))
        errors, warnings, end = parse_listing(lst)
        asm = {"errors": errors, "warnings": warnings, "end": end,
               "image": parse_lod(lod) if lod else []}
        res = {"name": case.get("name"), "status": None, "asm": asm}
        results[gi] = res
        hard = [e for e in errors if not HAZARD_RE.search(e)]
        if lod is None or end is None:
            res["status"] = "asm_error"
            if end is None:
                errors.append("end marker not assembled (stray END directive or fatal error?)")
            continue
        if hard and not case.get("allow_asm_errors"):
            res["status"] = "asm_error"
            continue
        with open(os.path.join(wdir, base + ".CMD"), "w", newline="") as f:
            f.write(make_cmd(case, base, end))
        simlist.append((gi, case))
    # phase 2: simulate, one fresh SIM56000 process per case
    pending = simlist
    while pending:
        maxc = max(_num(c.get("max_cycles", DEFAULT_MAX_CYCLES), "") for _, c in pending)
        bat = ["SIM56000 %s > NUL" % names[gi] for gi, _ in pending]
        exited = _launch(wdir, bat, lambda: _count(wdir, ".LOG"), 6 + maxc / SIM_CLOCKS_PER_SEC)
        nxt, failed = [], False
        for gi, case in pending:
            res = results[gi]
            log = _read(os.path.join(wdir, names[gi] + ".LOG"))
            parsed = parse_log(log, case, res["asm"]["end"]) if log else None
            if parsed:
                res.update(parsed)
            elif not failed:
                # first case without a complete log: it hung (or crashed); the
                # rest are rerun in a fresh DOSBox
                failed = True
                res["status"] = "error" if exited else "hang"
                res["error"] = "no complete simulator log (simulator %s)" % (
                    "exited early" if exited else "stopped responding; bad macro command?")
            else:
                nxt.append((gi, case))
        pending = nxt


def run_cases(cases, jobs=None, keep=False, workdir=None, verbose=False):
    """Run a list of case dicts; returns a list of result dicts (same order)."""
    t0 = time.monotonic()
    n = len(cases)
    if n == 0:
        return []
    jobs = max(1, min(jobs or os.cpu_count() or 1, n))
    workdir = workdir or os.environ.get("SIM56_WORKDIR") or os.path.join(HERE, "work")
    os.makedirs(workdir, exist_ok=True)
    top = tempfile.mkdtemp(prefix="sim56_", dir=workdir)
    results = {}
    chunks = [list(enumerate(cases))[i::jobs] for i in range(jobs)]
    threads = []
    for w, chunk in enumerate(chunks):
        wdir = os.path.join(top, "w%02d" % w)
        os.mkdir(wdir)
        t = threading.Thread(target=_worker, args=(chunk, results, wdir))
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    out = []
    for i in range(n):
        r = results.get(i) or {"name": cases[i].get("name"), "status": "error",
                               "error": "no result (worker failed)"}
        out.append(r)
    if not keep:
        shutil.rmtree(top, ignore_errors=True)
    elif verbose:
        print("work files kept in %s" % top, file=sys.stderr)
    if verbose:
        dt = time.monotonic() - t0
        print("%d cases, %d DOSBox workers, %.2f s wall, %.3f s/case" % (n, jobs, dt, dt / n),
              file=sys.stderr)
    return out


def to_hex(obj):
    if isinstance(obj, bool) or obj is None:
        return obj
    if isinstance(obj, int):
        return "$%X" % obj
    if isinstance(obj, list):
        return [to_hex(x) for x in obj]
    if isinstance(obj, dict):
        return {k: (v if k in ("name", "status", "error", "errors", "warnings") else to_hex(v))
                for k, v in obj.items()}
    return obj


# ----------------------------------------------------------------------------
# sanity cases (examples from the DSP56000/56001 User's Manual, Appendix A
# and Section 7 "pipeline effects")
# ----------------------------------------------------------------------------

SELFTEST = [
    ({"name": "MPY -X1,Y1,A (manual A-228 ex.1)",
      "source": "mpy -x1,y1,a #$543210,y0",
      "regs": {"x1": "$800000", "y1": "$C00000", "a": 0}},
     {"a2": 0xFF, "a1": 0xC00000, "a0": 0, "y0": 0x543210}),
    ({"name": "MAC X0,X0,A (manual MAC ex.1)",
      "source": "mac x0,x0,a x:(r2)+n2,y1",
      "regs": {"x0": "$123456", "a": "$00100000000000", "r2": 0x20, "n2": 3},
      "mem": [["x", 0x20, 0x777777]]},
     {"a2": 0, "a1": 0x1296CD, "a0": 0x9619C8, "y1": 0x777777, "r2": 0x23}),
    ({"name": "RND A case I", "source": "rnd a", "regs": {"a": "$00123456789ABC"}},
     {"a2": 0, "a1": 0x123456, "a0": 0}),
    ({"name": "RND A case II (tie, even -> stays)", "source": "rnd a",
      "regs": {"a": "$00123456800000"}},
     {"a2": 0, "a1": 0x123456, "a0": 0}),
    ({"name": "RND A case III (tie, odd -> up)", "source": "rnd a",
      "regs": {"a": "$00123455800000"}},
     {"a2": 0, "a1": 0x123456, "a0": 0}),
    ({"name": "4-quadrant DIV routine (manual DIV example)",
      "source": """
        abs a a,b
        eor x0,b b,x:$0
        and #$fe,ccr
        rep #$18
        div x0,a
        tfr a,b
        jpl savequo
        neg b
savequo: tfr x0,b b0,x1
        abs b
        add a,b
        jclr #23,x:$0,done
        move #$0,b0
        neg b
done:   nop""",
      "regs": {"a": "$000E66D7F2832C", "x0": "$123456", "x1": 0, "b": 0}},
     {"x1": 0x654321, "b2": 0, "b1": 0x000100, "b0": 0x654321,
      "a2": 0xFF, "a1": 0xEDCCAA, "a0": 0x654321}),
    ({"name": "DO / ENDDO (manual ENDDO example), y0=5 y1=3",
      "source": """
        do y0,next
        movec lc,a
        cmp y1,a
        jne onward
        enddo
        jmp next
onward: nop
next:   move #$123456,x1""",
      "regs": {"y0": 5, "y1": 3}, "dump_stack": True},
     {"x1": 0x123456, "a2": 0, "a1": 3, "a0": 0, "la": 0, "lc": 0, "sp": 0}),
    ({"name": "DO loop sum (5 x $010000) + pointer post-increment",
      "source": "clr a\ndo #5,lend\nadd y0,a\nmove a1,x:(r0)+\nlend:",
      "regs": {"y0": "$010000", "r0": 0x20}, "dump": [["x", 0x20, 6]]},
     {"a1": 0x050000, "r0": 0x25, "lc": 0, "la": 0, "sp": 0,
      "mem": [["x", 0x20, [0x10000, 0x20000, 0x30000, 0x40000, 0x50000, 0]]]}),
    ({"name": "Rn pipeline hazard (manual 7.2.1 case 2): old R0 used",
      "source": "move #$10,r0\nmove x:(r0),a",
      "mem": [["x", 0, 0xAAAAAA], ["x", 0x10, 0xBBBBBB]]},
     {"r0": 0x10, "a1": 0xAAAAAA, "a2": 0xFF}),
    ({"name": "JSR/RTS over a preset stack level, then timeout",
      "source": "ori #$01,ccr\njsr sub\nmove #1,r1\njmp *\nsub: move ssl,r4\nmove sp,r5\nrts",
      "stack": [["$1111", "$2222"]], "max_cycles": 300},
     {"status": "timeout", "r4": 0x0301, "r5": 2, "r1": 1, "sp": 1, "ssh": 0x1111, "ssl": 0x2222}),
]


def selftest(jobs=None, keep=False, workdir=None):
    cases = [c for c, _ in SELFTEST]
    res = run_cases(cases, jobs=jobs, keep=keep, workdir=workdir, verbose=True)
    bad = 0
    for (case, exp), r in zip(SELFTEST, res):
        want_status = exp.get("status", "ok")
        diffs = []
        if r.get("status") != want_status:
            diffs.append("status=%s (want %s) %s" % (r.get("status"), want_status,
                                                    r.get("error") or r.get("asm", {}).get("errors")))
        for k, v in exp.items():
            if k == "status":
                continue
            got = r.get("mem") if k == "mem" else r.get("regs", {}).get(k)
            if got != v:
                diffs.append("%s=%s want %s" % (k, to_hex(got), to_hex(v)))
        bad += bool(diffs)
        regs = r.get("regs", {})
        summary = "A=$%02X:%06X:%06X B=$%02X:%06X:%06X X1=$%06X cyc=%s" % tuple(
            [regs.get(k) or 0 for k in ("a2", "a1", "a0", "b2", "b1", "b0", "x1")] + [regs.get("cycles")])
        print("%s  %-55s %s" % ("FAIL" if diffs else "pass", case["name"], summary))
        for d in diffs:
            print("        " + d)
        if r.get("asm", {}).get("errors"):
            print("        assembler: %s" % "; ".join(r["asm"]["errors"]))
    print("%d/%d sanity cases passed" % (len(SELFTEST) - bad, len(SELFTEST)))
    return bad == 0


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("cases", nargs="?", help="JSON file with a list of cases, or - for stdin")
    ap.add_argument("-o", "--output", help="write results JSON here (default stdout)")
    ap.add_argument("-j", "--jobs", type=int, default=None, help="parallel DOSBox instances (default: CPU count)")
    ap.add_argument("--hex", action="store_true", help="emit numbers as hex strings")
    ap.add_argument("--keep", action="store_true", help="keep the DOS work directories")
    ap.add_argument("--workdir", help="parent dir for temporary DOS work dirs (default: ./work beside this script)")
    ap.add_argument("--selftest", action="store_true", help="run the built-in sanity cases")
    a = ap.parse_args(argv)
    if a.selftest:
        return 0 if selftest(a.jobs, a.keep, a.workdir) else 1
    if not a.cases:
        ap.error("no cases file given")
    data = json.load(sys.stdin if a.cases == "-" else open(a.cases))
    if isinstance(data, dict):
        data = data.get("cases", [data])
    res = run_cases(data, jobs=a.jobs, keep=a.keep, workdir=a.workdir, verbose=True)
    if a.hex:
        res = to_hex(res)
    text = json.dumps(res, indent=1)
    if a.output:
        with open(a.output, "w") as f:
            f.write(text + "\n")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
