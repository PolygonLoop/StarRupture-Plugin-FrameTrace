#!/usr/bin/env python3
"""
StarFrameTrace report: turns a session file (ModLoader/Logs/FrameTrace-<UTC time>.txt) into a
Markdown report of what was going on when the frame rate dropped.

Function names come from the game's own PDB, read here with llvm-symbolizer: the game never
loads it, so recording causes no freezes. Other modules (Wine/Windows DLLs, drivers) are named
from their export tables when their files can be found, otherwise shown as module+offset.

Usage (on your workstation; Python 3.8+):
    python3 frametrace_report.py [SESSION_FILE] --game-dir GAME_WIN64_DIR [--game-log StarRupture.log] [options]

    GAME_WIN64_DIR is StarRupture/Binaries/Win64, which holds the game exe and its .pdb.
    With --game-log, the report also names the functions in the log's ensure() stack traces (they
    show UnknownFunction while the freeze fix blocks the PDB in the game), writes a copy of the log
    with those names filled in, and lines the log's events up with each drop. The session file
    can be left out to do only that.

Options:
    -o FILE           where to write the report (default: next to the session file or log, .md)
    --game-log FILE   the game's StarRupture.log (or a backup of it) from the same session
    --extra-dir DIR   another folder to look for DLLs by name (repeatable), e.g. Proton's
                      files/lib/wine/x86_64-windows, for names in Wine's own DLLs
    --symbolizer EXE  llvm-symbolizer to use (default: found on PATH)
    --top N           functions per table (default 25)

Needs llvm-symbolizer (package "llvm" on most distributions) for game function names; without it
the report still has everything else, with addresses instead of names.

Nothing is uploaded anywhere; the script only reads the files you give it.
"""

import argparse
import bisect
import datetime as dt
import os
import re
import shutil
import struct
import subprocess
import sys
from collections import Counter, defaultdict

SYSTEM_MODULES = {"ntdll.dll", "kernelbase.dll", "kernel32.dll", "win32u.dll", "user32.dll"}
WAIT_WORDS = ("wait", "sleep", "delay", "yield", "futex", "select", "poll", "signalandwait")


# --------------------------------------------------------------------------- parsing

class Session:
    def __init__(self):
        self.header = {}
        self.modules = {}          # index -> dict(base, size, stamp, name)
        self.thread_names = {}     # tid -> name
        self.frames = []           # (index, t_end_us, dur_us, gt_cpu_us)
        self.samples = []          # (t_us, kind, frame, [(mod_index|None, offset)])
        self.thread_cpu = []       # (t_us, {tid: cpu_us})
        self.memory = []           # (t_us, dict)
        self.markers = []          # (t_us, source, text)
        self.drops = []            # dict(start_us, end_us, details)
        self.gpu = []              # (t_us, dict) from the sidecar
        self.ab = []               # dict(t_us, kind, values..., label)
        self.bad_lines = 0


def parse_session(path):
    s = Session()
    open_drop = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            kind, _, rest = line.partition(" ")
            try:
                if kind == "F":
                    a = rest.split()
                    s.frames.append((int(a[0]), int(a[1]), int(a[2]), int(a[3])))
                elif kind == "S":
                    a = rest.split()
                    addrs = []
                    for tok in a[3:]:
                        if tok.startswith("?"):
                            addrs.append((None, int(tok[1:], 16)))
                        else:
                            m, _, off = tok.partition("+")
                            addrs.append((int(m), int(off, 16)))
                    s.samples.append((int(a[0]), a[1], int(a[2]), addrs))
                elif kind == "T":
                    a = rest.split()
                    cpu = {}
                    for tok in a[1:]:
                        tid, _, us = tok.partition("=")
                        cpu[int(tid)] = int(us)
                    s.thread_cpu.append((int(a[0]), cpu))
                elif kind == "R":
                    a = rest.split()
                    values = {}
                    for tok in a[1:]:
                        k, _, v = tok.partition("=")
                        values[k] = int(v)
                    s.memory.append((int(a[0]), values))
                elif kind == "M":
                    a = rest.split(" ", 4)
                    s.modules[int(a[0])] = {"base": int(a[1], 16), "size": int(a[2], 16),
                                            "stamp": int(a[3], 16), "name": a[4]}
                elif kind == "N":
                    tid, _, name = rest.partition(" ")
                    s.thread_names[int(tid)] = name
                elif kind == "K":
                    a = rest.split(" ", 2)
                    s.markers.append((int(a[0]), a[1], a[2] if len(a) > 2 else ""))
                elif kind == "D":
                    a = rest.split(" ", 2)
                    t = int(a[0])
                    if a[1] == "start":
                        open_drop = {"start_us": t, "end_us": None, "details": a[2] if len(a) > 2 else ""}
                        s.drops.append(open_drop)
                    elif a[1] == "end" and open_drop is not None:
                        open_drop["end_us"] = t
                        open_drop["details_end"] = a[2] if len(a) > 2 else ""
                        open_drop = None
                elif kind == "G":
                    a = rest.split()
                    values = {}
                    for tok in a[1:]:
                        k, _, v = tok.partition("=")
                        values[k] = int(v, 16) if v.startswith("0x") else float(v)
                    s.gpu.append((int(a[0]), values))
                elif kind == "A":
                    head, _, label = rest.partition(" label=")
                    a = head.split()
                    if a[1] in ("baseline", "measure"):
                        entry = {"t_us": int(a[0]), "kind": a[1], "label": label}
                        for tok in a[2:]:
                            k, _, v = tok.partition("=")
                            entry[k] = int(v, 16) if v.startswith("0x") else float(v)
                        s.ab.append(entry)
                elif kind == "H":
                    for tok in rest.split():
                        k, _, v = tok.partition("=")
                        s.header[k] = v
                else:
                    s.bad_lines += 1
            except (ValueError, IndexError):
                s.bad_lines += 1
    # A drop still open at the end of the file ends with the last frame.
    if s.frames:
        last_t = s.frames[-1][1]
        for d in s.drops:
            if d["end_us"] is None:
                d["end_us"] = last_t
                d["unfinished"] = True
    return s


# --------------------------------------------------------------------------- PE helpers

def read_pe_info(path):
    """(TimeDateStamp, SizeOfImage, ImageBase, exports) of a PE file; exports = sorted [(rva, name)]."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"MZ":
        raise ValueError("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("not a PE file")
    machine, nsections, stamp = struct.unpack_from("<HHI", data, pe + 4)
    opt_size = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    if magic != 0x20B:
        raise ValueError("not a 64-bit PE file")
    image_base = struct.unpack_from("<Q", data, opt + 24)[0]
    size_of_image = struct.unpack_from("<I", data, opt + 56)[0]
    export_rva, export_size = struct.unpack_from("<II", data, opt + 112)
    sections = []
    sec = opt + opt_size
    for i in range(nsections):
        vsize, vaddr, rsize, raddr = struct.unpack_from("<IIII", data, sec + i * 40 + 8)
        sections.append((vaddr, max(vsize, rsize), raddr))

    def rva_to_offset(rva):
        for vaddr, size, raddr in sections:
            if vaddr <= rva < vaddr + size:
                return rva - vaddr + raddr
        return None

    exports = []
    if export_rva:
        off = rva_to_offset(export_rva)
        if off is not None:
            (nfuncs, nnames, funcs_rva, names_rva, ords_rva) = struct.unpack_from("<IIIII", data, off + 20)
            funcs_off, names_off, ords_off = rva_to_offset(funcs_rva), rva_to_offset(names_rva), rva_to_offset(ords_rva)
            if None not in (funcs_off, names_off, ords_off):
                for i in range(nnames):
                    name_rva = struct.unpack_from("<I", data, names_off + i * 4)[0]
                    ordinal = struct.unpack_from("<H", data, ords_off + i * 2)[0]
                    func_rva = struct.unpack_from("<I", data, funcs_off + ordinal * 4)[0]
                    if export_rva <= func_rva < export_rva + export_size:
                        continue  # forwarder string, not code
                    noff = rva_to_offset(name_rva)
                    if noff is None:
                        continue
                    end = data.index(b"\0", noff)
                    exports.append((func_rva, data[noff:end].decode("ascii", "replace")))
    exports.sort()
    return stamp, size_of_image, image_base, exports


def find_file(name, dirs):
    lower = name.lower()
    for d in dirs:
        if not d or not os.path.isdir(d):
            continue
        try:
            for entry in os.listdir(d):
                if entry.lower() == lower:
                    return os.path.join(d, entry)
        except OSError:
            continue
    return None


# --------------------------------------------------------------------------- symbolization

class Symbols:
    def __init__(self, session, game_dir, extra_dirs, symbolizer, notes):
        self.session = session
        self.notes = notes
        self.names = {}  # (mod, offset) -> list of names, innermost first
        self.dirs = [game_dir] + list(extra_dirs)
        self.symbolizer = symbolizer
        self.exe_name = session.header.get("exe", "").lower()
        self.exe_cache = {}  # rva -> names

    def resolve_all(self, keys):
        by_module = defaultdict(set)
        for mod, off in keys:
            by_module[mod].add(off)
        for mod, offsets in by_module.items():
            if mod is None:
                for off in offsets:
                    self.names[(mod, off)] = ["0x%x (no module)" % off]
                continue
            info = self.session.modules.get(mod)
            if info is None:
                for off in offsets:
                    self.names[(mod, off)] = ["module%d+0x%x" % (mod, off)]
                continue
            label = info["name"]
            path = find_file(label, self.dirs)
            resolved = {}
            if path:
                try:
                    stamp, size, image_base, exports = read_pe_info(path)
                except (OSError, ValueError) as e:
                    self.notes.append("Could not read %s: %s" % (label, e))
                    stamp = size = image_base = None
                    exports = []
                matches = stamp == info["stamp"] and size == info["size"]
                if stamp is not None and not matches:
                    self.notes.append("%s on disk is not the build that was running (timestamp or size differ): "
                                      "its names are left out. After a game update, old session files need the old "
                                      "exe and PDB." % label)
                elif label.lower() == self.exe_name:
                    resolved = self.symbolize_pdb(path, image_base, sorted(offsets))
                if matches and exports and not resolved:
                    resolved = self.from_exports(label, exports, offsets)
            for off in offsets:
                self.names[(mod, off)] = resolved.get(off) or ["%s+0x%x" % (label, off)]

    def from_exports(self, label, exports, offsets):
        # Several names can share one address (NtX and its ZwX alias): keep the most readable.
        best = {}
        for rva, name in exports:
            current = best.get(rva)
            if current is None or (current.startswith("Zw") and not name.startswith("Zw")) or \
                    (current.startswith("Zw") == name.startswith("Zw") and len(name) < len(current)):
                best[rva] = name
        exports = sorted(best.items())
        rvas = [r for r, _ in exports]
        out = {}
        for off in offsets:
            i = bisect.bisect_right(rvas, off) - 1
            if i >= 0 and off - rvas[i] < 0x10000:
                out[off] = ["%s!%s+0x%x" % (label, exports[i][1], off - rvas[i])]
        return out

    def symbolize_pdb(self, exe_path, image_base, offsets):
        if not self.symbolizer:
            self.notes.append("llvm-symbolizer not found: game functions are shown as addresses. Install the 'llvm' "
                              "package, or pass --symbolizer.")
            return {}
        pdb = os.path.splitext(exe_path)[0] + ".pdb"
        if not os.path.exists(pdb):
            self.notes.append("No %s next to the game exe: game functions are shown as addresses."
                              % os.path.basename(pdb))
            return {}
        print("Symbolizing %d game addresses with %s (a large PDB can take a minute)..." % (len(offsets), self.symbolizer),
              file=sys.stderr)
        stdin = "".join("0x%x\n" % (image_base + off) for off in offsets)
        try:
            run = subprocess.run([self.symbolizer, "--obj=" + exe_path, "--demangle", "--inlining", "--functions=linkage"],
                                 input=stdin, capture_output=True, text=True, timeout=1800)
        except (OSError, subprocess.TimeoutExpired) as e:
            self.notes.append("llvm-symbolizer failed: %s" % e)
            return {}
        blocks = run.stdout.split("\n\n")
        out = {}
        for off, block in zip(offsets, blocks):
            lines = [l for l in block.strip("\n").split("\n") if l]
            names = []
            for i in range(0, len(lines) - 1, 2):
                func, where = lines[i], lines[i + 1]
                if func == "??":
                    continue
                where = where.split("\\")[-1].split("/")[-1]  # file name only
                names.append(func if where.startswith("??") else "%s (%s)" % (func, where.rsplit(":", 1)[0]))
            if names:
                out[off] = names
        if not out and run.stderr:
            self.notes.append("llvm-symbolizer gave no names: %s" % run.stderr.strip().splitlines()[0])
        return out

    def exe_module(self):
        for info in self.session.modules.values():
            if info["name"].lower() == self.exe_name:
                return info
        return None

    def name_exe_addresses(self, addresses):
        """Names for absolute addresses inside the game exe (from the game log). {address: [names]}."""
        if not self.exe_name:
            return {}
        path = find_file(self.exe_name, self.dirs)
        if not path:
            self.notes.append("The game exe (%s) was not found in --game-dir: ensure traces keep UnknownFunction."
                              % self.exe_name)
            return {}
        try:
            stamp, size, image_base, _ = read_pe_info(path)
        except (OSError, ValueError) as e:
            self.notes.append("Could not read %s: %s" % (self.exe_name, e))
            return {}
        module = self.exe_module()
        base = module["base"] if module else image_base
        if module and (module["stamp"] != stamp or module["size"] != size):
            self.notes.append("The game exe on disk is not the build in the session: ensure traces keep UnknownFunction.")
            return {}
        if not module:
            self.notes.append("Ensure traces were named assuming the game exe and PDB on disk are the build that wrote "
                              "the log (there is no session file to check it against).")
        rvas = sorted({a - base for a in addresses if 0 <= a - base < size} - set(self.exe_cache))
        if rvas:
            self.exe_cache.update(self.symbolize_pdb(path, image_base, rvas))
        out = {}
        for a in addresses:
            names = self.exe_cache.get(a - base)
            if names:
                out[a] = names
        return out

    def frame_names(self, sample_addrs):
        """Names for one sample, innermost first. Callers' return addresses are looked up at -1."""
        names = []
        for i, (mod, off) in enumerate(sample_addrs):
            key = (mod, off if i == 0 or mod is None else off - 1)
            names.extend(self.names.get(key, ["?"]))
        return names


def lookup_keys(samples):
    keys = set()
    for _, _, _, addrs in samples:
        for i, (mod, off) in enumerate(addrs):
            keys.add((mod, off if i == 0 or mod is None else off - 1))
    return keys


# --------------------------------------------------------------------------- game log

LOG_LINE = re.compile(r"^\[(\d{4})\.(\d\d)\.(\d\d)-(\d\d)\.(\d\d)\.(\d\d):(\d{3})\]\[\s*\d+\](.*)$")
CALLSTACK = re.compile(r"\[Callstack\] 0x([0-9a-fA-F]+) ([^!\s]+)!(\S.*?)\s*(\[[^\]]*\])?\s*$")
CONDITION = re.compile(r"Ensure condition failed: (.*?)\s*\[File:([^\]]*)\]\s*\[Line: (\d+)\]")


class GameLog:
    def __init__(self, path):
        self.path = path
        self.lines = []      # raw lines
        self.events = []     # (datetime, line index, text after the timestamp)
        self.ensures = []    # dict(time, condition, file, line, frames=[(line index, address, module, function)])
        current = None
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            self.lines = f.read().split("\n")
        for i, raw in enumerate(self.lines):
            m = LOG_LINE.match(raw)
            if not m:
                continue
            when = dt.datetime(*map(int, m.groups()[:6]), int(m.group(7)) * 1000)
            text = m.group(8)
            self.events.append((when, i, text))
            if "=== Handled ensure: ===" in text:
                current = {"time": when, "condition": "?", "file": "", "line": "", "frames": []}
                self.ensures.append(current)
                continue
            if current is None:
                continue
            if "LogOutputDevice" not in text:
                current = None  # some other log line: the block is over
                continue
            c = CONDITION.search(text)
            if c:
                current["condition"] = c.group(1)
                current["file"] = c.group(2).split("\\")[-1].split("/")[-1]
                current["line"] = c.group(3)
                continue
            cs = CALLSTACK.search(text)
            if cs:
                current["frames"].append((i, int(cs.group(1), 16), cs.group(2), cs.group(3)))
            elif current["frames"] and text.rstrip().endswith("Error:"):
                current = None  # the empty line after the frames closes the block

    def exe_name(self):
        for e in self.ensures:
            for _, _, module, _ in e["frames"]:
                if module.lower().endswith(".exe"):
                    return module
        return ""


def name_ensures(game_log, symbols):
    """Names for the game-exe frames of each ensure trace, from the PDB. {address: [names]}.
    Every frame is a return address, so each is looked up one byte back, inside the call."""
    exe = symbols.exe_name
    addresses = {a for e in game_log.ensures for _, a, module, _ in e["frames"] if module.lower() == exe}
    if not addresses:
        return {}
    found = symbols.name_exe_addresses({a - 1 for a in addresses})
    return {a: found[a - 1] for a in addresses if a - 1 in found}


def write_named_log(game_log, names, path):
    lines = list(game_log.lines)
    changed = 0
    for e in game_log.ensures:
        for index, address, module, function in e["frames"]:
            if address in names and "UnknownFunction" in lines[index]:
                lines[index] = lines[index].replace("UnknownFunction []", " | ".join(names[address]), 1)
                changed += 1
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    return changed


def normalize_event(text):
    text = re.sub(r"0x[0-9a-fA-F]+", "0x?", text)
    text = re.sub(r"_C_\d+", "_C_N", text)
    text = re.sub(r"\d+", "N", text)
    return text.strip()


# --------------------------------------------------------------------------- stall causes

# Checked from the innermost frame outwards; the first frame that matches decides. So an OS wait
# inside FlushRenderingCommands counts as waiting on the render thread, and Mass code called from
# network replication counts as Mass.
CAUSES = [
    ("Shader / pipeline compile", ("pipelinestate", "createpipeline", "psoprecache", "pipelinecache", "compileshader",
                                   "shadercompil", "vkcreategraphicspipelines", "vkcreatecomputepipelines")),
    ("Garbage collection", ("collectgarbage", "incrementalpurgegarbage", "garbagecollect", "frealtimegc",
                            "conditionalcollectgarbage", "incrementaldestroygarbage")),
    ("Asset loading", ("flushasyncloading", "loadpackage", "asyncloading", "processasyncloading", "staticloadobject",
                       "fpackagereader", "iodispatcher", "levelstreaming", "streamablemanager")),
    ("Texture streaming", ("texturestreaming", "fstreamingmanager", "updateresourcestreaming", "fstreamingtexture",
                           "renderassetstreaming")),
    ("Waiting on render thread / GPU", ("frendercommandfence::wait", "flushrenderingcommands", "fframeendsync",
                                        "waitforrenderthread", "rhithreadfence", "waitforgpu", "blockuntilgpuidle")),
    ("Network / replication", ("unetdriver", "unetconnection", "replicationgraph", "receivedbunch", "freplayout",
                               "uactorchannel", "tickdispatch", "tickflush", "fobjectreplicator", "fastarray")),
    ("Mass entities (buildings, AI)", ("fmassentity", "umassprocessor", "fmassarchetype", "mass::", "umasssignal",
                                       "crmass", "massbuilding", "fmassobserver", "fmassentityquery")),
    ("Physics", ("chaos::", "fphysscene", "physicssolver", "fpbdrigids")),
    ("Animation", ("uaniminstance", "fanimnode", "fanimationevaluation", "parallelanimationevaluation", "animsequence")),
    ("UI", ("fslateapplication", "slate", "uwidget", "swidget", "umg")),
    ("Audio", ("audiomixer", "faudiodevice", "metasound")),
    ("Waiting on worker tasks", ("waituntiltaskscomplete", "ftaskgraph", "tasks::wait", "processthreaduntilidle",
                                 "processtasksuntilidle", "ftaskbase::wait")),
]


def classify(sample_addrs, symbols, session):
    names = [strip_location(n).lower() for n in symbols.frame_names(sample_addrs)]
    for name in names:
        for cause, patterns in CAUSES:
            if any(p in name for p in patterns):
                return cause
    if is_waiting(sample_addrs, symbols, session):
        return "Waiting (system call, cause unclear)"
    exe = symbols.exe_name
    if any(mod is not None and session.modules.get(mod, {}).get("name", "").lower() == exe for mod, _ in sample_addrs):
        return "Other game code"
    return "Other"


def cause_table(samples, symbols, session):
    counts = Counter(classify(addrs, symbols, session) for _, _, _, addrs in samples)
    return counts, len(samples)


THROTTLE_BITS = [(0x4, "power cap"), (0x8, "hardware slowdown"), (0x20, "thermal (driver)"),
                 (0x40, "thermal (hardware)"), (0x80, "power brake")]


def throttle_text(bits):
    return ", ".join(name for mask, name in THROTTLE_BITS if bits & mask) or "none"


# --------------------------------------------------------------------------- analysis helpers

def strip_location(name):
    return name.split(" (")[0]


def is_waiting(sample_addrs, symbols, session):
    if not sample_addrs:
        return False
    mod, off = sample_addrs[0]
    leaf = strip_location(symbols.frame_names(sample_addrs[:1])[0]).lower()
    if any(w in leaf for w in WAIT_WORDS):
        return True
    module = session.modules.get(mod, {}).get("name", "").lower() if mod is not None else ""
    return module in SYSTEM_MODULES


def function_tables(samples, symbols, session):
    """(self Counter, inclusive Counter, waiting count, total) over samples."""
    self_counts, incl_counts = Counter(), Counter()
    waiting = 0
    for _, _, _, addrs in samples:
        names = [strip_location(n) for n in symbols.frame_names(addrs)]
        if not names:
            continue
        self_counts[names[0]] += 1
        for n in set(names):
            incl_counts[n] += 1
        if is_waiting(addrs, symbols, session):
            waiting += 1
    return self_counts, incl_counts, waiting, len(samples)


def pct(part, whole):
    return 100.0 * part / whole if whole else 0.0


def fmt_utc(t0, t_us):
    if t0 is None:
        return "%.1f s" % (t_us / 1e6)
    return (t0 + dt.timedelta(microseconds=t_us)).strftime("%H:%M:%S")


def md_escape(text):
    return text.replace("|", "\\|").replace("<", "&lt;").replace(">", "&gt;")


# --------------------------------------------------------------------------- report

def gpu_between(s, start, end):
    return [v for t, v in s.gpu if start <= t <= end]


def mean(values):
    values = [v for v in values if v is not None and v >= 0]
    return sum(values) / len(values) if values else None


def build_report(s, symbols, top, notes, game_log=None, ensure_names=None):
    out = []
    w = out.append
    t0 = None
    try:
        t0 = dt.datetime.strptime(s.header.get("t0_utc", ""), "%Y-%m-%dT%H:%M:%S.%fZ")
    except ValueError:
        if s.header:
            notes.append("Session start time missing; times are shown as seconds since start.")

    durations = [f[2] for f in s.frames]
    total_s = sum(durations) / 1e6 if durations else 0
    slow_ms = int(s.header.get("slow_ms", "40"))
    slow_frames = [f for f in s.frames if f[2] >= slow_ms * 1000]

    w("# StarFrameTrace report")
    w("")
    if s.header:
        w("Session started %s UTC (times below are UTC, like the brackets in StarRupture.log). Plugin %s, game %s."
          % (s.header.get("t0_utc", "?"), s.header.get("plugin", "?"), s.header.get("exe", "?")))
    if game_log:
        w("Game log: %s (times are UTC)." % os.path.basename(game_log.path))
    w("")

    # Overview
    w("## Overview")
    w("")
    if durations:
        srt = sorted(durations)
        def pctl(p):
            return srt[min(len(srt) - 1, int(p * (len(srt) - 1) + 0.5))] / 1000.0
        worst = max(s.frames, key=lambda f: f[2])
        w("| | |")
        w("|---|---|")
        w("| Recorded | %.0f min, %d frames |" % (total_s / 60, len(s.frames)))
        w("| Average | %.1f fps |" % (len(durations) / total_s if total_s else 0))
        w("| Frame times | median %.1f ms, p99 %.1f ms, p99.9 %.1f ms |" % (pctl(0.5), pctl(0.99), pctl(0.999)))
        w("| Worst frame | %.0f ms at %s |" % (worst[2] / 1000.0, fmt_utc(t0, worst[1])))
        w("| Slow frames (>= %d ms) | %d |" % (slow_ms, len(slow_frames)))
        w("| Drops (under %s fps for a second or more) | %d |" % (s.header.get("drop_fps", "?"), len(s.drops)))
        w("| Game-thread samples | %d (%d in slow frames, %d baseline) |"
          % (len(s.samples), sum(1 for x in s.samples if x[1] == "s"), sum(1 for x in s.samples if x[1] == "b")))
        w("| Markers | %d |" % len(s.markers))
    elif game_log:
        w("No session file: this report covers the game log only.")
    else:
        w("No frames recorded.")
    w("")

    tid_name = dict(s.thread_names)

    def thread_label(tid):
        return tid_name.get(tid, "thread %d" % tid)

    def cpu_between(start, end):
        totals = Counter()
        for t, cpu in s.thread_cpu:
            if start <= t <= end:
                for tid, us in cpu.items():
                    totals[tid] += us
        return totals

    def memory_at(t):
        best = None
        for mt, values in s.memory:
            if mt <= t:
                best = values
            else:
                break
        return best

    # Drops
    if s.frames:
        w("## Drops")
        w("")
    if not s.frames:
        pass
    elif not s.drops:
        w("None: the frame rate never averaged under %s fps for a second. Raise DropFps in the plugin's settings "
          "to catch smaller dips." % s.header.get("drop_fps", "?"))
    else:
        have_gpu = bool(s.gpu)
        w("| # | Start | Length | Avg fps | Worst frame | Game thread CPU | Busiest threads | VRAM (start → end) |%s Markers |"
          % (" GPU load | VM steal |" if have_gpu else ""))
        w("|---|---|---|---|---|---|---|---|%s---|" % ("---|---|" if have_gpu else ""))
        for i, d in enumerate(s.drops, 1):
            frames = [f for f in s.frames if d["start_us"] <= f[1] <= d["end_us"]]
            wall = (d["end_us"] - d["start_us"]) / 1e6
            dur = sum(f[2] for f in frames)
            avg = len(frames) / (dur / 1e6) if dur else 0
            worst = max((f[2] for f in frames), default=0) / 1000.0
            gt = pct(sum(f[3] for f in frames), dur)
            cpu = cpu_between(d["start_us"], d["end_us"])
            busiest = ", ".join("%s %.0f%%" % (md_escape(thread_label(tid)), pct(us, wall * 1e6))
                                for tid, us in cpu.most_common(3)) or "n/a"
            m0, m1 = memory_at(d["start_us"]), memory_at(d["end_us"])
            vram = ("%.1f → %.1f / %.1f GB" % (m0["vram"] / 1024, m1["vram"] / 1024, m1["budget"] / 1024)
                    if m0 and m1 and m1.get("budget") else "n/a")
            marks = sum(1 for k in s.markers if d["start_us"] - 5e6 <= k[0] <= d["end_us"] + 5e6)
            gpu_cells = ""
            if have_gpu:
                g = gpu_between(s, d["start_us"], d["end_us"])
                util = mean([v.get("util") for v in g])
                steal = mean([v.get("steal") for v in g])
                gpu_cells = " %s | %s |" % ("%.0f%%" % util if util is not None else "n/a",
                                            "%.1f%%" % steal if steal is not None else "n/a")
            w("| %d | %s | %.1f s%s | %.1f | %.0f ms | %.0f%% | %s | %s |%s %s |"
              % (i, fmt_utc(t0, d["start_us"]), wall, " (to end)" if d.get("unfinished") else "", avg, worst, gt,
                 busiest, vram, gpu_cells, marks or ""))
        w("")
        w("Game thread CPU near 100% means the game's own code was the limit; well under it means the game thread "
          "was waiting (on the render thread, the GPU, a lock or the disk), so look at the other threads, VRAM and GPU "
          "load. VM steal above a few percent means the host was busy with something else.")
    if s.frames:
        w("")

    # Game thread functions
    slow_samples = [x for x in s.samples if x[1] == "s"]
    base_samples = [x for x in s.samples if x[1] == "b"]
    if s.frames:
        w("## Where the game thread's time went in slow frames")
        w("")
    if not s.frames:
        pass
    elif not slow_samples:
        w("No samples from slow frames (none happened, or SampleGameThread was off).")
        w("")
    else:
        ss, si, swait, sn = function_tables(slow_samples, symbols, s)
        bs, bi, bwait, bn = function_tables(base_samples, symbols, s)
        w("%d samples from slow frames. Waiting (sleeping or blocked in a system call): %.0f%% in slow frames, "
          "%.0f%% in normal play." % (sn, pct(swait, sn), pct(bwait, bn)))
        w("")
        sc, scn = cause_table(slow_samples, symbols, s)
        bc, bcn = cause_table(base_samples, symbols, s)
        w("### By cause")
        w("")
        w("Each sample is put under the first recognizable thing on its stack, counting from where the thread "
          "actually was. Without the game's PDB most land under \"Other game code\".")
        w("")
        w("| Cause | Slow frames | Normal play |")
        w("|---|---|---|")
        for cause, count in sc.most_common():
            w("| %s | %.0f%% | %s |" % (cause, pct(count, scn), "%.0f%%" % pct(bc[cause], bcn) if bcn else "n/a"))
        w("")
        w("### Most time including what they call (inclusive)")
        w("")
        w("| Function | Slow frames | Normal play |")
        w("|---|---|---|")
        for name, count in si.most_common(top):
            w("| %s | %.1f%% | %s |" % (md_escape(name), pct(count, sn), "%.1f%%" % pct(bi[name], bn) if bn else "n/a"))
        w("")
        w("### Most time in the function itself (self)")
        w("")
        w("| Function | Slow frames | Normal play |")
        w("|---|---|---|")
        for name, count in ss.most_common(top):
            w("| %s | %.1f%% | %s |" % (md_escape(name), pct(count, sn), "%.1f%%" % pct(bs[name], bn) if bn else "n/a"))
        w("")
        if bn:
            rows = []
            for name, count in si.items():
                share = pct(count, sn)
                base = pct(bi[name], bn)
                if share >= 5 and share >= 2 * max(base, 0.5):
                    rows.append((share - base, name, share, base))
            rows.sort(reverse=True)
            w("### Much more common in slow frames than in normal play")
            w("")
            if rows:
                w("These are the best leads: functions that take far more of the game thread's time when frames are slow.")
                w("")
                w("| Function | Slow frames | Normal play |")
                w("|---|---|---|")
                for _, name, share, base in rows[:top]:
                    w("| %s | %.1f%% | %.1f%% |" % (md_escape(name), share, base))
            else:
                w("Nothing stands out: slow frames spend their time much like normal frames, just more of it. That "
                  "points away from one misbehaving function, towards general load, or to a wait (see above).")
            w("")

        # Per drop
        if s.drops:
            w("### Per drop")
            w("")
            for i, d in enumerate(s.drops, 1):
                in_drop = [x for x in s.samples if d["start_us"] <= x[0] <= d["end_us"]]
                if not in_drop:
                    continue
                _, di, dwait, dn = function_tables(in_drop, symbols, s)
                dc, dcn = cause_table(in_drop, symbols, s)
                w("**Drop %d** (%s, %d samples): causes %s. Top functions: %s"
                  % (i, fmt_utc(t0, d["start_us"]), dn,
                     ", ".join("%s %.0f%%" % (c, pct(n, dcn)) for c, n in dc.most_common(3)),
                     "; ".join("%s %.0f%%" % (md_escape(n), pct(c, dn)) for n, c in di.most_common(6))))
                w("")

    # Threads
    if s.thread_cpu:
        w("## CPU time by thread")
        w("")
        start, end = (s.frames[0][1], s.frames[-1][1]) if s.frames else (0, 0)
        whole = cpu_between(start, end)
        wall = (end - start) or 1
        drop_cpu, drop_wall = Counter(), 0
        for d in s.drops:
            drop_cpu.update(cpu_between(d["start_us"], d["end_us"]))
            drop_wall += d["end_us"] - d["start_us"]
        w("Share of one CPU core, over the session and during drops.")
        w("")
        w("| Thread | Session | During drops |")
        w("|---|---|---|")
        for tid, us in whole.most_common(15):
            w("| %s | %.0f%% | %s |" % (md_escape(thread_label(tid)), pct(us, wall),
                                       "%.0f%%" % pct(drop_cpu[tid], drop_wall) if drop_wall else "n/a"))
        w("")

    # Memory
    if s.memory:
        w("## Memory and VRAM")
        w("")
        vram = [m["vram"] for _, m in s.memory if m.get("budget")]
        budget = [m["budget"] for _, m in s.memory if m.get("budget")]
        ws = [m["ws"] for _, m in s.memory]
        faults = sorted(s.memory, key=lambda x: x[1].get("pf", 0), reverse=True)[:3]
        if vram:
            near = sum(1 for v, b in zip(vram, budget) if b and v >= 0.95 * b)
            w("- VRAM: peak %.1f GB of a %.1f GB budget; at or above 95%% of the budget for %d of %d seconds."
              % (max(vram) / 1024, max(budget) / 1024, near, len(vram)))
            if near:
                w("  Running at the budget makes the driver move textures in and out of video memory, which causes "
                  "stutter: lower texture quality or resolution and see if the drops go away.")
        else:
            w("- VRAM: no data (the video memory query was unavailable).")
        w("- Process memory (working set): %.1f to %.1f GB." % (min(ws) / 1024, max(ws) / 1024))
        if faults and faults[0][1].get("pf"):
            w("- Most page faults in one second: %s." % ", ".join(
                "%d at %s" % (m.get("pf", 0), fmt_utc(t0, t)) for t, m in faults))
        w("")

    # GPU and VM
    if s.gpu:
        w("## GPU and VM (from the sidecar)")
        w("")
        def gpu_line(values, label):
            util = mean([v.get("util") for v in values])
            clk = mean([v.get("clk") for v in values])
            power = mean([v.get("power") for v in values])
            temps = [v.get("temp") for v in values if v.get("temp", -1) >= 0]
            steal = [v.get("steal") for v in values if v.get("steal", -1) >= 0]
            iowait = mean([v.get("iowait") for v in values])
            bits = 0
            for v in values:
                bits |= int(v.get("throttle", 0))
            w("| %s | %s | %s | %s | %s | %s | %s | %s |" % (
                label,
                "%.0f%%" % util if util is not None else "n/a",
                "%.0f MHz" % clk if clk is not None else "n/a",
                "%.0f C" % max(temps) if temps else "n/a",
                "%.0f W" % power if power is not None else "n/a",
                throttle_text(bits),
                "%.1f%% (max %.1f%%)" % (sum(steal) / len(steal), max(steal)) if steal else "n/a",
                "%.1f%%" % iowait if iowait is not None else "n/a"))
        w("| | GPU load | GPU clock | GPU max temp | Power | Throttle reasons seen | VM steal | I/O wait |")
        w("|---|---|---|---|---|---|---|---|")
        gpu_line([v for _, v in s.gpu], "Session")
        in_drops = [v for d in s.drops for v in gpu_between(s, d["start_us"], d["end_us"])]
        if in_drops:
            gpu_line(in_drops, "During drops")
        w("")
        w("GPU load near 100% during drops means the GPU is the limit (settings that cost GPU time help most). "
          "Throttle reasons during drops mean the GPU slowed itself down for power or heat. VM steal above a few "
          "percent means the host gave the CPU time to something else.")
        w("")

    # Settings A/B
    if s.ab:
        w("## Settings A/B")
        w("")
        w("Each Measure compared with the Baseline before it (averages over the recording window).")
        w("")
        w("| Time | Run | Change | fps | p99 ms | VRAM avg MB | Game thread % | Render thread % | GPU % |")
        w("|---|---|---|---|---|---|---|---|---|")
        base = None
        def cell(entry, key, fmt):
            value = entry.get(key, -1)
            if value is None or value < 0:
                return "n/a"
            text = fmt % value
            if entry["kind"] == "measure" and base and base.get(key, -1) >= 0:
                text += " (%+.1f)" % (value - base[key])
            return text
        for entry in s.ab:
            if entry["kind"] == "baseline":
                base = entry
            w("| %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                fmt_utc(t0, entry["t_us"]), entry["kind"].capitalize(), md_escape(entry.get("label") or "-"),
                cell(entry, "fps", "%.1f"), cell(entry, "p99", "%.1f"), cell(entry, "vram", "%.0f"),
                cell(entry, "gt", "%.0f"), cell(entry, "rt", "%.0f"), cell(entry, "gpu", "%.0f")))
        w("")

    # Game log
    if game_log:
        names = ensure_names or {}
        w("## Ensures in the game log")
        w("")
        if not game_log.ensures:
            w("None in this log.")
            w("")
        else:
            groups = defaultdict(list)
            for e in game_log.ensures:
                groups[(e["condition"], e["file"], e["line"])].append(e)
            w("| Count | Condition | Where | First (UTC) |")
            w("|---|---|---|---|")
            for (cond, file, line), items in sorted(groups.items(), key=lambda kv: kv[1][0]["time"]):
                w("| %d | `%s` | %s:%s | %s |" % (len(items), md_escape(cond), file, line,
                                                  items[0]["time"].strftime("%H:%M:%S")))
            w("")
            for (cond, file, line), items in sorted(groups.items(), key=lambda kv: kv[1][0]["time"]):
                e = items[0]
                w("**`%s`** (%s:%s), first at %s:" % (md_escape(cond), file, line, e["time"].strftime("%H:%M:%S")))
                w("")
                w("```")
                shown = 0
                for _, address, module, function in e["frames"]:
                    if shown >= 18:
                        w("  ... %d more" % (len(e["frames"]) - shown))
                        break
                    label = " | ".join(names[address]) if address in names else (
                        "%s!%s" % (module, function) if "UnknownFunction" not in function else "%s @ 0x%x" % (module, address))
                    w("  %s" % label)
                    shown += 1
                w("```")
                w("")

        # Around each drop
        if s.drops and t0:
            w("## The game log around each drop")
            w("")
            w("Game log lines from 5 s before each drop until 2 s after it, grouped (numbers replaced by N). "
              "StarFrameTrace's own lines and the ensure blocks (listed above) are left out.")
            w("")
            for i, d in enumerate(s.drops, 1):
                start = t0 + dt.timedelta(microseconds=d["start_us"] - 5e6)
                end = t0 + dt.timedelta(microseconds=d["end_us"] + 2e6)
                counts = Counter()
                for when, _, text in game_log.events:
                    # Ensures are listed on their own; their block lines would only crowd the list.
                    if start <= when <= end and "[Plugin:StarFrameTrace]" not in text and "LogOutputDevice: Error:" not in text:
                        counts[normalize_event(text)] += 1
                ensures = [e for e in game_log.ensures if start <= e["time"] <= end]
                w("**Drop %d** (%s):%s" % (i, fmt_utc(t0, d["start_us"]),
                                           " %d ensure(s): %s." % (len(ensures), ", ".join("`%s`" % md_escape(e["condition"]) for e in ensures)) if ensures else ""))
                if counts:
                    for text, n in counts.most_common(8):
                        w("- %d× %s" % (n, md_escape(text[:160])))
                else:
                    w("- nothing in the game log")
                w("")

        # Log line rate
        own = "[Plugin:StarFrameTrace]"
        per_second = Counter(when.replace(microsecond=0) for when, _, text in game_log.events if own not in text)
        if per_second:
            values = sorted(per_second.values())
            median = values[len(values) // 2]
            w("## Busiest seconds in the game log")
            w("")
            w("Lines per second: median %d over %d seconds with any lines. A burst of hundreds of lines can cost frames "
              "by itself." % (median, len(values)))
            w("")
            w("| Second (UTC) | Lines | Mostly | During a drop |")
            w("|---|---|---|---|")
            for second, n in per_second.most_common(5):
                kinds = Counter(normalize_event(text)[:100] for when, _, text in game_log.events
                                if when.replace(microsecond=0) == second and own not in text)
                in_drop = ""
                if t0 and s.drops:
                    us = (second - t0).total_seconds() * 1e6
                    hits = [str(j) for j, d in enumerate(s.drops, 1) if d["start_us"] - 1e6 <= us <= d["end_us"] + 1e6]
                    in_drop = ", ".join(hits)
                w("| %s | %d | %s | %s |" % (second.strftime("%H:%M:%S"), n, md_escape(kinds.most_common(1)[0][0]), in_drop or "-"))
            w("")

    # Markers
    if s.markers:
        w("## Markers")
        w("")
        for t, source, text in s.markers:
            near = [i for i, d in enumerate(s.drops, 1) if d["start_us"] - 5e6 <= t <= d["end_us"] + 5e6]
            w("- %s (%s)%s%s" % (fmt_utc(t0, t), source, ": " + md_escape(text) if text else "",
                                " — during or near drop %s" % ", ".join(map(str, near)) if near else ""))
        w("")

    if notes or s.bad_lines:
        w("## Notes")
        w("")
        for n in notes:
            w("- %s" % n)
        if s.bad_lines:
            w("- %d unreadable line(s) in the session file were skipped (a session cut short ends mid-line)." % s.bad_lines)
        w("")
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description="Turn a StarFrameTrace session file into a Markdown report.")
    ap.add_argument("session", nargs="?", default=None, help="FrameTrace-<time>.txt (optional with --game-log)")
    ap.add_argument("--game-dir", default=None, help="StarRupture/Binaries/Win64 (holds the exe and its .pdb)")
    ap.add_argument("--game-log", default=None, help="the game's StarRupture.log from the same session")
    ap.add_argument("--extra-dir", action="append", default=[], help="another folder to find DLLs in (repeatable)")
    ap.add_argument("--symbolizer", default=None)
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("-o", "--output", default=None)
    args = ap.parse_args()
    if not args.session and not args.game_log:
        ap.error("give a session file, --game-log, or both")

    notes = []
    session = parse_session(args.session) if args.session else Session()
    game_log = GameLog(args.game_log) if args.game_log else None
    symbolizer = args.symbolizer or shutil.which("llvm-symbolizer")
    if not args.game_dir:
        notes.append("No --game-dir given: game functions are shown as addresses.")
    symbols = Symbols(session, args.game_dir, args.extra_dir, symbolizer, notes)
    if not symbols.exe_name and game_log:
        symbols.exe_name = game_log.exe_name().lower()
    symbols.resolve_all(lookup_keys(session.samples))
    ensure_names = name_ensures(game_log, symbols) if game_log and args.game_dir else {}
    report = build_report(session, symbols, args.top, notes, game_log, ensure_names)

    base = args.session or args.game_log
    output = args.output or os.path.splitext(base)[0] + ".report.md"
    with open(output, "w", encoding="utf-8") as f:
        f.write(report)
    print("Report written to %s" % output)
    if game_log and ensure_names:
        named = os.path.splitext(output)[0] + ".named.log"
        changed = write_named_log(game_log, ensure_names, named)
        print("Game log with %d ensure frame(s) named: %s" % (changed, named))


if __name__ == "__main__":
    main()
