#!/usr/bin/env python3
"""Run the bench ELF under unicorn (RV32IMC) and count executed instructions.

Counting: a UC_HOOK_BLOCK callback adds each executed translation block's
instruction count (decoded once from the code bytes: RVC = 2 bytes, else 4),
so the totals are exact. The warm-up frames run without hooks (full speed);
the hooks are attached at bench_measure_begin(). Phase boundaries come from
stores to BENCH_MARK_ADDR (see src/bench_mark.h); the running count is
snapshotted at each one (attribution error <= one block, a few instructions).

ROM: the firmware takes soft-float and libgcc from the mask ROM (RVfplib, via
esp32c2.rom.rvfp.ld, which run.sh links too); --rom-elf maps that ROM's code
and constant data from Espressif's esp-rom-elfs image, so those calls run the
real ROM code and are counted like any other instruction.

Cost model (what the "ms" column means and does not include): 1 instruction
per cycle at 120 MHz; no flash-cache misses (code and tables in flash cost
the same as ROM/SRAM); multi-cycle mul/div, taken branches and load-use
stalls are not modelled; the SPI transfer of the frame (~23 ms per frame at
40 MHz on the device) is NOT included.

Per-function profile: every executed instruction address is attributed to
  * its ELF function symbol (self count; inlined code counts in its caller), and
  * the innermost inlined source function (addr2line -i), which keeps e.g.
    analog::impl::bg_chrono separate even when GCC inlined it into render().
"""
import argparse
import bisect
import json
import multiprocessing as mp
import os
import struct
import subprocess
import sys
import time

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection
from unicorn import UC_ARCH_RISCV, UC_HOOK_BLOCK, UC_HOOK_MEM_WRITE, UC_MODE_RISCV32, Uc, UcError
from unicorn.riscv_const import UC_RISCV_REG_PC, UC_RISCV_REG_RA

MARK_ADDR = 0x60000000
PHASE_OF_MARK = {1: "begin", 2: "clear", 3: "rows", 4: "text", 5: "other", 0x10: "other", 0x11: "other",
                 0x100: "other", 0x1FF: "done"}
CFG_FIELDS = ["page", "bg", "cond", "wlayout", "design", "around", "has_weather", "warmup", "frames",
              "strip_mask"]  # int32 each, then el, temp (float)
COND_NAMES = ["sunny", "clear-night", "partlycloudy", "cloudy", "fog", "rainy", "pouring", "snowy",
              "snowy-rainy", "hail", "lightning", "lightning-rainy", "windy", "exceptional"]


# Mask ROM regions taken from the ROM ELF (code + jump tables, constant data).
ROM_CODE = (0x40000000, 0x40090000)
ROM_DATA = (0x3FF40000, 0x3FF50000)


def load_rom(path):
    """ROM image: [(addr, bytes)] of its code and rodata sections, plus function
    ranges (ROM asm routines carry no symbol sizes: a global symbol runs to the next)."""
    secs = []
    names = {}
    with open(path, "rb") as f:
        elf = ELFFile(f)
        for sec in elf.iter_sections():
            a = sec["sh_addr"]
            if sec["sh_type"] == "SHT_PROGBITS" and sec["sh_flags"] & 2 and sec["sh_size"] and (
                    ROM_CODE[0] <= a < ROM_CODE[1] or ROM_DATA[0] <= a < ROM_DATA[1]):
                secs.append((a, sec.data()))
            if isinstance(sec, SymbolTableSection):
                for sym in sec.iter_symbols():
                    if (sym.name and sym["st_info"]["bind"] == "STB_GLOBAL"
                            and sym["st_info"]["type"] in ("STT_FUNC", "STT_NOTYPE")
                            and ROM_CODE[0] <= sym["st_value"] < ROM_CODE[1]):
                        names.setdefault(sym["st_value"], sym.name)
    addrs = sorted(names)
    end = max(a + len(d) for a, d in secs if ROM_CODE[0] <= a < ROM_CODE[1])
    funcs = [(a, (addrs[i + 1] if i + 1 < len(addrs) else end) - a, "rom:" + names[a])
             for i, a in enumerate(addrs)]
    return secs, funcs


class Elf:
    def __init__(self, path, rom=None):
        self.path = path
        with open(path, "rb") as f:
            elf = ELFFile(f)
            self.entry = elf.header["e_entry"]
            self.segments = [(s["p_vaddr"], s.data(), s["p_memsz"]) for s in elf.iter_segments()
                             if s["p_type"] == "PT_LOAD"]
            self.syms = {}
            funcs = []
            for sec in elf.iter_sections():
                if not isinstance(sec, SymbolTableSection):
                    continue
                for s in sec.iter_symbols():
                    if s.name:
                        self.syms.setdefault(s.name, s["st_value"])
                    if s["st_info"]["type"] == "STT_FUNC" and s["st_size"] > 0:
                        funcs.append((s["st_value"], s["st_size"], s.name))
        self.rom_secs = []
        if rom:
            self.rom_secs, rom_funcs = load_rom(rom)
            funcs += rom_funcs
            self.segments += [(a, d, len(d)) for a, d in self.rom_secs]
        funcs.sort()
        self.func_addrs = [f[0] for f in funcs]
        self.funcs = funcs

    def func_of(self, addr):
        i = bisect.bisect_right(self.func_addrs, addr) - 1
        if i >= 0:
            a, size, name = self.funcs[i]
            if addr < a + size:
                return name
        return "?%08x" % addr


def insn_addrs(code, base):
    out = []
    i = 0
    while i < len(code):
        out.append(base + i)
        i += 4 if (code[i] & 3) == 3 else 2
    return out


def run_config(args):
    """Emulate one config; returns phase counts (+ block counts for profiling)."""
    elf_path, rom_path, cfg, profile, ppm_path, limit = args
    elf = Elf(elf_path, rom_path)
    uc = Uc(UC_ARCH_RISCV, UC_MODE_RISCV32)
    uc.mem_map(0x40000000, 1 << 20)  # mask ROM image + the bench's "ROM" window (link.ld)
    uc.mem_map(ROM_DATA[0], ROM_DATA[1] - ROM_DATA[0])  # mask ROM constants (e.g. libgcc's __clz_tab)
    uc.mem_map(0x42000000, 4 << 20)
    uc.mem_map(0x3FC80000, 1 << 20)
    uc.mem_map(MARK_ADDR, 0x1000)
    for vaddr, data, memsz in elf.segments:  # includes the ROM sections
        uc.mem_write(vaddr, data)
    raw = struct.pack("<10i2f", *[int(cfg[k]) for k in CFG_FIELDS], float(cfg["el"]), float(cfg["temp"]))
    uc.mem_write(elf.syms["bench_cfg"], raw)

    t0 = time.time()
    uc.emu_start(elf.entry, elf.syms["bench_measure_begin"])
    t_warm = time.time() - t0

    st = {"total": 0, "last": 0, "phase": "other", "aborted": False, "strip0": 0}
    strip_cost = [0, 0, 0, 0]  # rows+text per strip (summed over measured frames)
    phases = {"begin": 0, "clear": 0, "rows": 0, "text": 0, "other": 0}
    ninsn = {}
    counts_by_phase = {k: {} for k in phases}
    cur = {"counts": counts_by_phase["other"]}
    strips = []
    frame_img = {}
    mask = int(cfg["strip_mask"])
    drawn = [k for k in range(4) if mask & (1 << k)]

    # soft-float/libm cost charged to the call site that entered it (nested libm -> libgcc calls
    # included): set on entry to such a routine from other code, cleared when control is back at ra
    sf_entries = {a for a, _sz, name in elf.funcs if is_soft_float(name)}
    sf_by_site = {}
    sfc = {"ret": None, "key": None}

    def on_block(uc_, addr, size, _ud):
        key = (addr << 12) | size
        n = ninsn.get(key)
        if n is None:
            n = len(insn_addrs(bytes(uc_.mem_read(addr, size)), addr)) if size else 0
            ninsn[key] = n
        st["total"] += n
        if profile:
            if sfc["ret"] is not None and addr == sfc["ret"]:
                sfc["ret"] = None
            if sfc["ret"] is None and addr in sf_entries:
                ra = uc_.reg_read(UC_RISCV_REG_RA)
                sfc["ret"] = ra
                sfc["key"] = (st["phase"], ra)
            if sfc["ret"] is not None:
                k2 = sfc["key"]
                sf_by_site[k2] = sf_by_site.get(k2, 0) + n
        if profile:
            counts = cur["counts"]
            counts[key] = counts.get(key, 0) + 1
        if st["total"] > limit:
            st["aborted"] = True
            uc_.emu_stop()

    def on_mark(uc_, _access, _addr, _size, value, _ud):
        ph = PHASE_OF_MARK.get(value & 0xFFFFFFFF, "other")
        tot = st["total"]
        phases[st["phase"]] = phases.get(st["phase"], 0) + tot - st["last"]
        st["last"] = tot
        if value == 0x10:
            strips.clear()
        if value == 3:
            st["strip0"] = tot
        if value == 5:  # a strip finished: grab its 60 rows for the picture
            k = drawn[len(strips) % len(drawn)]
            strips.append(k)
            strip_cost[k] += tot - st["strip0"]
            if ppm_path:
                frame_img[k] = bytes(uc_.mem_read(elf.syms["bench_strip_buf"], 240 * 60 * 2))
        st["phase"] = ph if ph != "done" else "other"
        cur["counts"] = counts_by_phase[st["phase"]]

    uc.hook_add(UC_HOOK_BLOCK, on_block)
    uc.hook_add(UC_HOOK_MEM_WRITE, on_mark, begin=MARK_ADDR, end=MARK_ADDR + 3)
    uc.ctl_flush_tb()  # blocks translated during the warm-up carry no hook calls
    t1 = time.time()
    err = None
    try:
        uc.emu_start(elf.syms["bench_measure_begin"], elf.syms["bench_done"])
    except UcError as e:
        err = "%s at pc=%08x" % (e, uc.reg_read(UC_RISCV_REG_PC))
    t_meas = time.time() - t1
    phases["other"] += st["total"] - st["last"]
    frames = max(1, int(cfg["frames"]))
    res = {"cfg": cfg, "phases": {k: v / frames for k, v in phases.items()}, "total": st["total"] / frames,
           "aborted": st["aborted"], "error": err,
           "strips": [v / frames for v in strip_cost], "t_warm": t_warm, "t_meas": t_meas,
           "missing_glyphs": struct.unpack("<I", bytes(uc.mem_read(elf.syms["bench_missing_glyphs"], 4)))[0]}
    if profile:
        res["blocks"] = {ph: dict(d) for ph, d in counts_by_phase.items()}
        res["sf_sites"] = sf_by_site
    if ppm_path and frame_img:
        write_ppm(ppm_path, frame_img)
    return res


def write_ppm(path, strips):
    out = bytearray(b"P6 240 240 255\n")
    for k in range(4):
        buf = strips.get(k, bytes(240 * 60 * 2))
        for i in range(0, len(buf), 2):
            v = (buf[i] << 8) | buf[i + 1]  # display byte order: big-endian RGB565 in memory
            r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
            out += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
    with open(path, "wb") as f:
        f.write(out)


SOFT_FLOAT = ("__addsf3", "__subsf3", "__mulsf3", "__divsf3", "__fixsfsi", "__fixunssfsi", "__floatsisf",
              "__floatunsisf", "__eqsf2", "__nesf2", "__ltsf2", "__lesf2", "__gtsf2", "__gesf2", "__unordsf2",
              "__extendsfdf2", "__truncdfsf2", "__adddf3", "__subdf3", "__muldf3", "__divdf3", "__fixdfsi",
              "__floatsidf", "__ltdf2", "__gtdf2", "__ledf2", "__gedf2", "__eqdf2", "__nedf2")
MATH_PREFIX = ("sinf", "cosf", "sqrtf", "floorf", "ceilf", "expf", "powf", "fmodf", "lroundf", "roundf",
               "atan2f", "atanf", "logf", "fabsf", "__ieee754", "__kernel_", "__math_", "__sin", "__cos",
               "__exp", "__pow", "__log", "__rem_pio2", "scalbnf", "lround", "floor", "sqrt")


def is_soft_float(name):
    if name.startswith("rom:"):  # ROM RVfplib / libgcc: rom:_rvfp__mulsf3, rom:__call__rvfp__mulsf3, ...
        name = name[4:]
        name = name[7:] if name.startswith("__call_") else name
        name = name[5:] if name.startswith("_rvfp") else name
    return name in SOFT_FLOAT or name.startswith(MATH_PREFIX) or name.endswith(("sf3", "sf2", "df3", "df2"))


def profile(elf, blocks, addr2line):
    sym = {}
    per_addr = {}
    for key, c in blocks.items():
        addr, size = key >> 12, key & 0xFFF
        code = elf_code(elf, addr, size)
        for a in insn_addrs(code, addr):
            per_addr[a] = per_addr.get(a, 0) + c
    for a, c in per_addr.items():
        name = elf.func_of(a)
        sym[name] = sym.get(name, 0) + c
    inl = {}
    if addr2line:
        addrs = sorted(per_addr)
        names = innermost(addr2line, elf.path, addrs)
        for a in addrs:
            n = names.get(a) or elf.func_of(a)
            inl[n] = inl.get(n, 0) + per_addr[a]
    return sym, inl




def elf_code(elf, addr, size):
    for vaddr, data, _ in elf.segments:
        if vaddr <= addr < vaddr + len(data):
            return data[addr - vaddr: addr - vaddr + size]
    return b""


def innermost(addr2line, elf_path, addrs):
    """Innermost (inlined) function per address, via addr2line -f -i -C -a."""
    inp = "\n".join("0x%x" % a for a in addrs) + "\n"
    out = subprocess.run([addr2line, "-e", elf_path, "-f", "-i", "-C", "-a"], input=inp, capture_output=True,
                         text=True).stdout.split("\n")
    names = {}
    cur = None
    expect_func = False
    for ln in out:
        if ln.startswith("0x") and all(ch in "0123456789abcdefx" for ch in ln.strip()):
            cur = int(ln, 16)
            expect_func = True
            continue
        if expect_func and cur is not None:
            if ln.strip() != "??":  # no debug info (e.g. mask ROM code): callers fall back to the symbol
                names[cur] = ln.strip()
            expect_func = False
    return names


def short(name, width=70):
    # drop argument lists for readability
    depth = 0
    out = []
    for ch in name:
        if ch == "(":
            if depth == 0:
                out.append("()")
            depth += 1
        elif ch == ")":
            depth -= 1
        elif depth == 0:
            out.append(ch)
    s = "".join(out)
    return s if len(s) <= width else s[: width - 3] + "..."


def build_configs():
    base = dict(page=0, bg=0, cond=2, wlayout=0, design=0, around=0, has_weather=1, warmup=3, frames=1,
                strip_mask=0xF, el=30.0, temp=23.4)
    cfgs = []

    def add(name, **kw):
        c = dict(base)
        c.update(kw)
        c["name"] = name
        cfgs.append(c)

    for cond in range(14):
        add("digital sky %-15s el=30" % COND_NAMES[cond], cond=cond)
    for cond in (0, 2, 5, 7, 10):
        add("digital sky %-15s el=-20" % COND_NAMES[cond], cond=cond, el=-20.0)
    fun = ["aurora", "synthwave", "starfield", "candy", "plasma", "lava", "ocean", "bokeh"]
    for bg in range(1, 9):
        add("digital fun %d %-12s" % (bg, fun[bg - 1]), bg=bg)
    for wl in range(3):
        add("weather layout %s (partlycloudy)" % "ABC"[wl], page=2, wlayout=wl)
    names = ["bauhaus", "station", "dress", "field", "skydial", "chrono"]
    for d in range(6):
        for ar in (0, 1):
            add("analog %d %-8s around=%d" % (d, names[d], ar), page=1, design=d, around=ar)
    return cfgs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--addr2line", default=None)
    ap.add_argument("--rom-elf", default=None,
                    help="ESP32-C2 mask ROM ELF (esp-rom-elfs), for the ROM soft-float/libgcc calls")
    ap.add_argument("-j", "--jobs", type=int, default=min(16, os.cpu_count() or 1))
    ap.add_argument("--filter", default="", help="only configs whose name contains this text")
    ap.add_argument("--frames", type=int, default=1, help="measured frames per config (averaged)")
    ap.add_argument("--warmup", type=int, default=3, help="unmeasured warm-up frames (tms += 125 ms each)")
    ap.add_argument("--chrono-strips", default="0xF",
                    help="strip mask for the chronograph configs (hex/int). Default 0xF = full frame "
                         "(~1.5e9 instructions, ~2.5 min to emulate); e.g. 0x1 = strip 0 only, x4 extrapolated")
    ap.add_argument("--limit", type=float, default=4e9, help="abort a config after this many instructions")
    ap.add_argument("--top", type=int, default=3, help="profile the N most expensive configs")
    ap.add_argument("--ppm", default=None, help="directory: write each config's last frame as PPM")
    ap.add_argument("--json", default=None, help="write raw results here")
    a = ap.parse_args()

    if a.rom_elf is None:
        probe = Elf(a.elf)
        if any(ROM_CODE[0] <= v < 0x40090000 and k.startswith("__") for k, v in probe.syms.items()):
            sys.exit("emu.py: the ELF calls mask ROM routines (esp32c2.rom.rvfp.ld); pass --rom-elf")
    cfgs = [c for c in build_configs() if a.filter in c["name"]]
    chrono_mask = int(a.chrono_strips, 0)
    for c in cfgs:
        c["frames"] = a.frames
        c["warmup"] = a.warmup
        if c["page"] == 1 and c["design"] == 5:
            c["strip_mask"] = chrono_mask
    if a.ppm:
        os.makedirs(a.ppm, exist_ok=True)

    def ppm_for(c):
        if not a.ppm:
            return None
        return os.path.join(a.ppm, "".join(ch if ch.isalnum() else "_" for ch in c["name"]).strip("_") + ".ppm")

    jobs = [(a.elf, a.rom_elf, c, True, ppm_for(c), a.limit) for c in cfgs]
    t0 = time.time()
    with mp.Pool(a.jobs) as pool:
        results = pool.map(run_config, jobs, chunksize=1)
    wall = time.time() - t0

    elf = Elf(a.elf, a.rom_elf)
    _ELF[0] = elf
    print()
    print("Instructions per frame (RV32IMC, -Os, unicorn exact count); ms = instructions / 120e3 (1 IPC @ 120 MHz)")
    print("MODEL LIMITS: 1 instruction per cycle; no flash-cache misses; multi-cycle mul/div and pipeline stalls "
          "not modelled;\n  the SPI transfer of the frame (~23 ms per frame at 40 MHz) is NOT included; soft-float "
          "and libgcc run the\n  mask ROM's code%s; printf/mem*/str* are the toolchain's newlib-nano, not the ROM's." % (
              "" if a.rom_elf else " (NOT mapped: --rom-elf missing)"))
    print("begin = clockui::begin_frame(); clear = auto-clear fill of the 4 strip buffers (only with the yaml's "
          "auto_clear_enabled: true); rows = sky/icons rows + draw_pixels_at (analog: whole analog::render); "
          "text = text formatting + it.print calls; other = strip loop overhead")
    hdr = "%-40s %11s %10s %12s %11s %9s %12s %8s" % ("config", "begin", "clear", "rows/render", "text",
                                                    "other", "total", "ms")
    print(hdr)
    print("-" * len(hdr))
    for r in results:
        c = r["cfg"]
        p = r["phases"]
        nstrips = bin(int(c["strip_mask"]) & 0xF).count("1")
        scale = 4.0 / nstrips if nstrips and nstrips < 4 else 1.0
        rows, text, clear, other = p["rows"] * scale, p["text"] * scale, p["clear"] * scale, p["other"] * scale
        total = p["begin"] + rows + text + clear + other
        r["est_total"] = total
        flag = ""
        if scale != 1.0:
            flag += " (strips %s x%.0f)" % ("".join(str(k) for k in range(4) if int(c["strip_mask"]) & (1 << k)),
                                          scale)
        if r["aborted"]:
            flag += " ABORTED at limit"
        if r["error"]:
            flag += " ERROR " + r["error"]
        if r["missing_glyphs"]:
            flag += " missing-glyphs=%d" % r["missing_glyphs"]
        print("%-40s %11s %10s %12s %11s %9s %12s %8.1f%s" % (
            c["name"], fmt(p["begin"]), fmt(clear), fmt(rows), fmt(text), fmt(other), fmt(total), total / 120e3,
            flag))
    print("\nPer-strip cost (rows+text of each 60-row strip, M instructions; the whole update() runs without "
          "yielding, so the 5 s task watchdog sees the frame total):")
    for r in results:
        if r["est_total"] > 30e6:
            print("  %-40s %s" % (r["cfg"]["name"], "  ".join("%7.1f" % (v / 1e6) if v else "      -"
                                                             for v in r["strips"])))
    print("\n(emulation wall time %.0f s, %d configs, %d jobs)" % (wall, len(results), a.jobs))

    # profile the most expensive configs, plus the most expensive one of each page kind
    ranked = sorted(results, key=lambda r: -r["est_total"])
    worst = ranked[: a.top]
    if a.top:
        for kind in ("digital sky", "digital fun", "weather", "analog 4"):
            pick = next((r for r in ranked if r["cfg"]["name"].startswith(kind)), None)
            if pick is not None and pick not in worst:
                worst.append(pick)
    for r in worst:
        frames = max(1, r["cfg"]["frames"])
        merged = {}
        for d in r["blocks"].values():
            for k, c in d.items():
                merged[k] = merged.get(k, 0) + c
        sym, inl = profile(elf, merged, a.addr2line)
        meas = sum(sym.values())
        print("\n== %s: profile of the measured strips (%s instructions/frame) ==" % (
            r["cfg"]["name"], fmt(meas / frames)))
        print_top("by ELF symbol (self; code GCC inlined counts in its caller)", sym, meas, frames, 12)
        if inl:
            print_top("by innermost source function (inlined code attributed via addr2line -i)", inl, meas, frames,
                      15)
        sf = {k: v for k, v in sym.items() if is_soft_float(k)}
        if sf:
            print_top("soft-float / libm routines: %s instructions/frame = %.0f%% of the frame" % (
                fmt(sum(sf.values()) / frames), 100.0 * sum(sf.values()) / max(1, meas)), sf, meas, frames, 20,
                min_share=0.001)
        sites = r.get("sf_sites") or {}
        if sites and a.addr2line:
            ras = sorted({ra for _ph, ra in sites})
            names = innermost(a.addr2line, elf.path, [ra - 2 for ra in ras])
            by_fn = {}
            for (ph, ra), v in sites.items():
                fn = "%s  [%s]" % (names.get(ra - 2) or elf.func_of(ra - 2), ph)
                by_fn[fn] = by_fn.get(fn, 0) + v
            print_top("soft-float/libm cost by calling source function [phase] (incl. nested libm->libgcc)",
                      by_fn, meas, frames, 12)
        for ph in ("begin", "rows", "text"):
            d = r["blocks"].get(ph) or {}
            n = sum(c * ninsn_of(k) for k, c in d.items())
            if n < 0.05 * meas:
                continue
            psym, pinl = profile(elf, d, a.addr2line)
            print_top("phase '%s' (%s instructions/frame), by innermost source function" % (ph, fmt(n / frames)),
                      pinl or psym, meas, frames, 8)
    if a.json:
        for r in results:
            r.pop("blocks", None)
            r.pop("sf_sites", None)
        with open(a.json, "w") as f:
            json.dump(results, f, indent=1)


def ninsn_of(key):
    return len(insn_addrs_len(key))


def insn_addrs_len(key):
    return _key_insns.setdefault(key, insn_addrs(elf_code(_ELF[0], key >> 12, key & 0xFFF), key >> 12))


_key_insns = {}
_ELF = [None]


def print_top(title, d, total, frames, n, min_share=0.0):
    print("  -- %s" % title)
    for name, v in sorted(d.items(), key=lambda kv: -kv[1])[:n]:
        if v < min_share * total:
            break
        print("    %12s  %5.1f%%  %s" % (fmt(v / max(1, frames)), 100.0 * v / max(1, total), short(name)))


def fmt(v):
    return "{:,}".format(int(round(v)))


if __name__ == "__main__":
    main()
