#!/usr/bin/env python3
"""Post-generate step: inject Beavis and Butt-Head's generated-code hooks.

Run by tools/regen.sh after `snesrecomp generate`, and by the one-click
launcher builder, so both produce the same tree.

All hooks serve the 16:9 widescreen mode. Each reads the live side margin
from src/dc_widescreen.c (BbWsSpriteMargin: the widescreen side width while a
level is on screen in 16:9, else 0); at 0 every injected expression is the
authentic constant / comparison, so the 4:3 path stays bit-identical.

1. Sprite window (bank $00 sprite emitter). An object is drawn only while
   its screen X + $40 < $180 ($00:C746, i.e. [-64, 320)); each piece only in
   [-15, 272) ($00:C7B4, and $00:C895 for the flipped path). Widened by m on
   both sides: $40 + m / $180 + 2m, $FFF1 - m / $110 + m.

2. Enemy spawn points (bank $02). $02:D360 sends an enemy to x = -50 or 305,
   $02:D386 places one at x = 255 or 0 -- inside the 16:9 picture. Each moves
   out by m. (The bank $01 edge spawn at $01:9EBF runs on the interpreter;
   dc_widescreen.c updates its operands.)

3. NOT the player area. When the camera stops scrolling for an encounter,
   $00:F9C1 clamps the player's screen X ($1F30) to [20, 230] (with copies
   at $01:F79D, $01:E3D0 and the interpreted $01:F1B3). Widening those let
   the player walk into the margins, but every enemy's movement and attack
   ranges are tied to the 4:3 screen (about 30 compares against $1B72), so
   none could reach a player standing there and the encounter -- which
   holds the camera -- never ended (level 1: camera locked for the rest of
   a 60 s walk). The walls stay where the game has them.

The Y tests in the same functions (CMP #$FFF1 / CMP #$00E0 in $C7DD/$C8B5)
are left alone. Idempotent (injected lines carry a /*BBWS*/ marker); fails
loudly when an anchor is missing, so a generator change cannot silently drop
a hook.
"""
import argparse
import pathlib
import re
import sys
import traceback

_LOG = None
MARK = "/*BBWS*/"
PROTO = (f"{MARK} extern int BbWsSpriteMargin(void); extern void BbWsOamX(unsigned, unsigned); extern int BbWsActMargin(unsigned, unsigned); extern RecompReturn BbWsDrawObj(CpuState *); extern unsigned char g_bb_mclk[2]; "
         "/* widescreen hooks (src/dc_widescreen.c) */")
M = "BbWsSpriteMargin()"
A = "BbWsActMargin(cpu->D, cpu->Y)"

# (file, block, authentic constant, replacement, carry treatment)
#   carry: None      -- leave the compare as generated
#          "signed"  -- the compare that follows becomes signed while m > 0
#                       (BbWsCmpBias); kept for hooks that need a negative bound
#          "below5"  -- carry = x < 5 - m (signed) while m > 0
SITES = [
    # 1. sprite window
    ("bank00_v2.c", "0x00C740", "0x40", f"(uint16)(0x40 + {M})", None),
    ("bank00_v2.c", "0x00C740", "0x180", f"(uint16)(0x180 + 2 * {M})", None),
    ("bank00_v2.c", "0x00C7A0", "0xfff1", f"(uint16)(0xfff1 - {M})", None),
    ("bank00_v2.c", "0x00C7B9", "0x110", f"(uint16)(0x110 + {M})", None),
    ("bank00_v2.c", "0x00C877", "0xfff1", f"(uint16)(0xfff1 - {M})", None),
    ("bank00_v2.c", "0x00C89A", "0x110", f"(uint16)(0x110 + {M})", None),
    # 2. enemy spawns
    ("bank02_v2.c", "0x02D36E", "0xffce", f"(uint16)(0xffce - {M})", None),
    ("bank02_v2.c", "0x02D377", "0x131", f"(uint16)(0x131 + {M})", None),
    ("bank02_v2.c", "0x02D393", "0xff", f"(uint16)(0xff + {M})", None),
    ("bank02_v2.c", "0x02D3A3", "0x0", f"(uint16)(0x0 - {M})", None),
    # 5. level-object life window. Objects placed in the level map come to
    #    life when their camera offset is in [-60, 314) ($02:D125/D13D), and
    #    any object past slot 3 is freed once its screen X leaves [-60, 315)
    #    ($01:FEAD: FEBC/FEC3; two compiled copies). Both edges sit about
    #    60 px past the 4:3 screen: outside the 16:9 picture, but inside
    #    21:9 and 32:9, where objects then popped in and out.
    #    Activation widens per entry (BbWsActMargin): encounter markers (kind
    #    $26) keep the authentic window, as each sets the camera's stop 81 px
    #    past where the camera is when it comes to life -- woken early, the
    #    camera stopped short of the encounter and never moved on.
    ("bank02_v2.c", "0x02D125", "0xffc4", f"(uint16)(0xffc4 - {A})", None),
    ("bank02_v2.c", "0x02D13D", "0x13a", f"(uint16)(0x13a + {A})", None),
    ("bank01_v2.c", "0x01FEBC", "0x13b", f"(uint16)(0x13b + {M})", None),
    ("bank01_v2.c", "0x01FEBC", "0x13b", f"(uint16)(0x13b + {M})", None),
    ("bank01_v2.c", "0x01FEC3", "0xffc4", f"(uint16)(0xffc4 - {M})", None),
    ("bank01_v2.c", "0x01FEC3", "0xffc4", f"(uint16)(0xffc4 - {M})", None),
]
BLOCK = re.compile(r"cpu_trace_block\(cpu, (0x[0-9A-F]{6})\)")
# 4. Full sprite X for ultrawide (BbWsOamX, src/dc_widescreen.c). OAM keeps
#    9 bits of X, so with margins past ~120 px a right-margin X and a
#    wrapped left-margin X share values. After each of the emitter's two
#    OAM X stores (STA $7E2000,X at $00:C7D4 and $00:C900; A holds the full
#    16-bit X there) the host records it; dc_widescreen.c turns the records
#    into the PPU's per-sprite right-margin hints.
OAM_STORE = re.compile(r"^(\s*)cpu_write8\(cpu, \(uint8\)\(\(\(\(uint32\)0x7e2000 \+ \(uint32\)cpu->X\)\) >> 16\), "
                       r"\(uint16\)\(\(\(uint32\)0x7e2000 \+ \(uint32\)cpu->X\)\), (_v\d+)\);$")
OAM_HOOK = "BbWsOamX(cpu->X, {var}); " + "/*BBWS*/"
MCLK_OLD = "((g_memsel && (cpu->PB & 0x80)) ? 6 : 8)"
MCLK_NEW = "g_bb_mclk[(g_memsel && (cpu->PB & 0x80)) ? 1 : 0]"
CARRY = re.compile(r"^(\s*)cpu->_flag_C = \(\((_v\d+) & 0xFFFF\) >= \((_v\d+) & 0xFFFF\)\) \? 1 : 0;$")


def log(msg: str) -> None:
    """Print, and append to build/snesrecomp_rebuild.log: the launcher does
    not capture this script's output, so a failure here was silent."""
    print(msg, flush=True)
    if _LOG is not None:
        try:
            with open(_LOG, "a", encoding="utf-8") as f:
                f.write(msg + "\n")
        except OSError:
            pass


def carry_line(indent, a, c, kind):
    if kind == "signed":
        return (f"{indent}cpu->_flag_C = ((uint16)({a} ^ BbWsCmpBias()) >= "
                f"(uint16)({c} ^ BbWsCmpBias())) ? 1 : 0; {MARK}")
    if kind == "below5":
        return (f"{indent}cpu->_flag_C = ({M} ? ((int16)({a}) < (int16)(0x5 - {M})) : "
                f"(({a} & 0xFFFF) >= ({c} & 0xFFFF))) ? 1 : 0; {MARK}")
    raise ValueError(kind)


def inject(path: pathlib.Path, sites) -> int:
    text = path.read_text(encoding="utf-8")
    newline = "\r\n" if "\r\n" in text else "\n"
    lines = text.split(newline)
    done = [False] * len(sites)
    pending = None          # (site index, const var) awaiting its carry line
    block = None
    changed = 0
    for i, line in enumerate(lines):
        m = BLOCK.search(line)
        if m:
            block = m.group(1)
            pending = None
            continue
        if pending is not None:
            k, var = pending
            if MARK in line and "_flag_C" in line:
                pending = None
                continue
            cm = CARRY.match(line)
            if cm and cm.group(3) == var:
                lines[i] = carry_line(cm.group(1), cm.group(2), var, sites[k][4])
                changed += 1
                pending = None
                continue
        for k, (_, blk, const, expr, carry) in enumerate(sites):
            if blk != block or done[k]:
                continue
            if MARK in line and (f"= {expr};" in line or
                                 (expr == const and f"= {const};" in line)):
                done[k] = True
                if carry:
                    pending = (k, re.search(r"uint16 (_v\d+) =", line).group(1))
                break
            m = re.match(r"^(\s*)uint16 (_v\d+) = " + re.escape(const) + r";$", line)
            if m:
                if expr != const:
                    lines[i] = f"{m.group(1)}uint16 {m.group(2)} = {expr}; {MARK}"
                else:
                    lines[i] = f"{line} {MARK}"
                changed += 1
                done[k] = True
                if carry:
                    pending = (k, m.group(2))
                break
    if path.name == "bank00_v2.c":
        # 6. Margin sprites cost no SNES CPU time: both calls of the per-object
        #    draw ($00:C706, from $00:CDB4 and the $00:CA7F wrapper) go
        #    through BbWsDrawObj, which hands back the clock an object only
        #    the margin shows spent (the game's own lag stays as it was).
        draws = 0
        for i, line in enumerate(lines):
            if "_r = bank_00_C706_M1X0(cpu);" in line:
                lines[i] = line.replace("_r = bank_00_C706_M1X0(cpu);",
                                        "_r = BbWsDrawObj(cpu); " + MARK)
                changed += 1
                draws += 1
            elif "_r = BbWsDrawObj(cpu);" in line:
                draws += 1
        if draws != 2:
            raise SystemExit(f"post_generate: ERROR: expected 2 calls of the object draw "
                             f"in {path.name}, found {draws}")
        stores = 0
        i = 0
        while i < len(lines):
            m = OAM_STORE.match(lines[i])
            if m:
                stores += 1
                hook = m.group(1) + OAM_HOOK.format(var=m.group(2))
                if i + 1 >= len(lines) or lines[i + 1].strip() != hook.strip():
                    lines.insert(i + 1, hook)
                    changed += 1
                i += 1
            i += 1
        if stores != 2:
            raise SystemExit(f"post_generate: ERROR: expected 2 sprite OAM X stores in "
                             f"{path.name}, found {stores}")
    # 7. CPU overclock (src/dc_overclock.c): the clocks a cycle costs come
    #    from g_bb_mclk[FastROM] instead of the constants 8 / 6.
    for i, line in enumerate(lines):
        if MCLK_OLD in line:
            lines[i] = line.replace(MCLK_OLD, MCLK_NEW)
            changed += 1
    missing = [f"{s[1]}:{s[2]}" for k, s in enumerate(sites) if not done[k]]
    if missing:
        raise SystemExit(f"post_generate: ERROR: hook anchor(s) missing in "
                         f"{path.name}: {', '.join(missing)}")
    if not any(PROTO in l for l in lines):
        lines = [l for l in lines if not (l.startswith(MARK) and "extern" in l)]
        for i, l in enumerate(lines):
            if l.startswith('#include "funcs.h"'):
                lines.insert(i + 1, PROTO)
                break
        else:
            raise SystemExit(f'post_generate: ERROR: no #include "funcs.h" in {path.name}')
        changed += 1
    if changed:
        path.write_text(newline.join(lines), encoding="utf-8")
    return changed


def main() -> int:
    global _LOG
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--project-root", default=".")
    ap.add_argument("--gen-dir", default="src/gen")
    args = ap.parse_args()
    root = pathlib.Path(args.project_root).resolve()
    _LOG = root / "build" / "snesrecomp_rebuild.log"
    gen = pathlib.Path(args.gen_dir)
    if not gen.is_absolute():
        gen = root / gen
    if not gen.is_dir():
        log(f"post_generate: ERROR: generated dir {gen} is missing")
        return 1
    for name in sorted({s[0] for s in SITES}):
        n = inject(gen / name, [s for s in SITES if s[0] == name])
        log(f"post_generate: {name}: {n} edit(s)")
    log(f"post_generate: ok, {len(SITES)} widescreen hook sites in {gen}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except BaseException:
        log("post_generate: ERROR:\n" + traceback.format_exc())
        raise SystemExit(1)
