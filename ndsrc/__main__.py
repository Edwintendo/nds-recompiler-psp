"""ndsrc command line.

  python -m ndsrc go    GAME.nds | games/<CODE>     init if needed, then build for the PSP
  python -m ndsrc init  GAME.nds [--dir games] [--decomp DIR]   new game project (games/<CODE>/)
  python -m ndsrc build games/<CODE> [--pc] [--no-psp] [-j N] [--retranslate]

Lower level:
  python -m ndsrc rom  GAME.nds  -o build/game [--symbols symbols.txt] [--seeds seeds.txt]
  python -m ndsrc raw  code.bin  --base 0x02000000 [--entry ADDR] [--thumb] -o build/x

Output: <out>/gen/*.c (translated code), <out>/nds_image.bin (the guest memory image
the runtime loads) and <out>/report.txt. Build with mk/Makefile.host or mk/Makefile.psp.
Everything in <out> is made from your ROM: keep it to yourself.
"""
import argparse
import os
import sys

from .image import Image
from .analysis.functions import discover
from .backend_c import emit, emit_header
from .nds import load_rom, write_image
from .symbols import load_symbols


def _int(s):
    return int(s, 0)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="ndsrc", description="DS ARM9 static recompiler (to C, for the PSP)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("init", help="create a game project from a ROM")
    p.add_argument("rom")
    p.add_argument("--dir", default="games", help="where projects live (default: games)")
    p.add_argument("--name", help="project folder name (default: the game code)")
    p.add_argument("--decomp", help="a decompilation of this game (ds-decomp config/<CODE>/arm9): "
                                    "its symbols.txt give every function and its name")
    p = sub.add_parser("go", help="ROM or project in, PSP build out: init (if needed) + build")
    p.add_argument("target", help="a .nds file or a games/<CODE> folder")
    p.add_argument("-j", "--jobs", type=int)
    p.add_argument("--decomp", help="as for init: use this decompilation's symbol files")
    p = sub.add_parser("build", help="translate (if needed) and build a game project")
    p.add_argument("project")
    p.add_argument("--pc", action="store_true", help="also build the PC version (Linux/WSL)")
    p.add_argument("--no-psp", action="store_true", help="do not build the PSP version")
    p.add_argument("-j", "--jobs", type=int)
    p.add_argument("--retranslate", action="store_true", help="translate again even if nothing changed")
    for name in ("rom", "raw"):
        p = sub.add_parser(name)
        p.add_argument("input")
        p.add_argument("-o", "--out", required=True)
        p.add_argument("--symbols", action="append", default=[], help="ds-decomp symbols.txt or plain seed list")
        p.add_argument("--seeds", action="append", default=[], help="alias of --symbols")
        p.add_argument("--no-scan", action="store_true", help="do not seed functions from literal-pool pointers")
        p.add_argument("--no-fold", action="store_true", help="do not fold literal-pool loads into constants")
        p.add_argument("--hooks", action="append", default=[], help="HLE hook file (see ndsrc/hooks.py)")
        p.add_argument("--overlays", default="all", help="'all', 'none' or a comma list of overlay ids")
        p.add_argument("--overlay-symbols", default=None,
                       help="directory with ovNNN/symbols.txt (ds-decomp layout) for overlay seeds")
        p.add_argument("--exact", action="store_true",
                       help="do not assume the ARM calling convention (full register write-back at every call)")
        if name == "raw":
            p.add_argument("--base", type=_int, required=True)
            p.add_argument("--entry", type=_int)
            p.add_argument("--thumb", action="store_true")
    a = ap.parse_args(argv)
    if a.cmd == "init":
        from .project import init
        init(a.rom, a.dir, a.name, a.decomp)
        return 0
    if a.cmd == "go":
        from .project import go
        return go(a.target, jobs=a.jobs, decomp=a.decomp)
    if a.cmd == "build":
        from .project import build
        return build(a.project, psp=not a.no_psp, pc=a.pc, jobs=a.jobs, retranslate=a.retranslate)

    if a.cmd == "rom":
        img = load_rom(a.input)
    else:
        with open(a.input, "rb") as f:
            img = Image.raw(f.read(), a.base, a.entry, a.thumb)
        img.overlays = []

    seeds, names, all_seeds = set(), {}, set()
    for p in a.symbols + a.seeds:
        s, n = load_symbols(p)
        all_seeds |= s           # addresses in overlays are used when those are discovered
        seeds |= {k for k in s if img.is_code(k[0])}
        names.update(n)
    from .hooks import load_hooks
    hooks = load_hooks(a.hooks)
    seeds |= set(hooks.funcs)
    if seeds:
        print(f"{len(seeds)} seeds from symbol files and hooks")

    funcs = discover(img, seeds=seeds, names=names, scan_pointers=not a.no_scan)

    # Overlays are discovered before anything is emitted, and calls between modules seed
    # the other side: static functions that only overlays call (BL or code pointers) and
    # overlay functions that the static module or other overlays call directly.
    ov_data = getattr(img, "overlay_data", {})
    ov_results = {}
    if a.overlays != "none" and ov_data:
        from .image import Image as _Image, Segment as _Segment
        from .analysis.functions import at_function_start
        wanted = sorted(set(ov_data) if a.overlays == "all" else {int(x) for x in a.overlays.split(",")} & set(ov_data))
        ov_seeds = {oid: set() for oid in wanted}
        ov_names = {}
        oimgs = {}
        for oid in wanted:
            base, data, sinit = ov_data[oid]
            oimgs[oid] = _Image(img.segments + [_Segment(base, data, f"ov{oid:03d}")], img.entry, img.entry_thumb)
            if a.overlay_symbols:
                sp = os.path.join(a.overlay_symbols, f"ov{oid:03d}", "symbols.txt")
                if os.path.exists(sp):
                    s_, n_ = load_symbols(sp)
                    ov_seeds[oid] |= s_
                    ov_names[oid] = n_
            ov_seeds[oid] |= {k for k in all_seeds if base <= k[0] < base + len(data)}
            for p_ in sinit:     # static initialisers of the overlay
                ov_seeds[oid].add((p_ & ~1, bool(p_ & 1)))

        def route(targets):
            """split call targets outside the static module among the overlays"""
            added = False
            for t in targets:
                for oid in wanted:
                    base, data, _ = ov_data[oid]
                    if not (base <= t[0] < base + len(data)) or t in ov_seeds[oid]:
                        continue
                    # overlays share addresses: only where the target looks like a function
                    if t[1] or at_function_start(oimgs[oid], t[0]):
                        ov_seeds[oid].add(t)
                        added = True
            return added

        for rnd in range(4):
            static_out = set()
            for f in funcs:
                static_out |= set(f.ext_calls) | {t for t in f.tails if not img.is_code(t[0])}
            route(static_out)
            known = {(f.addr, f.thumb) for f in funcs}
            outside, cross = set(), set()
            for oid in wanted:
                base, data, _ = ov_data[oid]
                ofuncs = discover(oimgs[oid], seeds=ov_seeds[oid], names=ov_names.get(oid, {}),
                                  scan_pointers=not a.no_scan, region=(base, base + len(data)),
                                  prefix=f"fn_o{oid:03d}", log=lambda *x: None)
                ov_results[oid] = ofuncs
                mine = lambda x: base <= x < base + len(data)
                for f in ofuncs:
                    for t in set(f.calls) | set(f.tails) | set(f.ext_calls):
                        if mine(t[0]):
                            continue
                        if img.is_code(t[0]):
                            if t not in known:
                                outside.add(t)
                        else:
                            cross.add(t)
                    for v in f.code_ptrs:   # pointers to static code (callbacks, constructors)
                        t = (v & ~1, bool(v & 1))
                        if mine(t[0]) or not img.is_code(t[0]) or t in known:
                            continue
                        if t[1] or at_function_start(img, t[0]):
                            outside.add(t)
            more_ov = route(cross)
            if outside:
                print(f"{len(outside)} static functions called only from overlays")
                seeds |= outside
                funcs = discover(img, seeds=seeds, names=names, scan_pointers=not a.no_scan)
            if not outside and not more_ov:
                break

    gen = os.path.join(a.out, "gen")
    os.makedirs(gen, exist_ok=True)
    for old in os.listdir(gen):
        if old.endswith(".c") or old.endswith(".h"):
            os.remove(os.path.join(gen, old))
    st = emit(img, funcs, gen, fold_literals=not a.no_fold, abi_calls=not a.exact, hooks=hooks)
    emitters = [st]
    all_funcs = list(funcs)
    if ov_results:
        from .nds import overlay_hash
        for oid in sorted(ov_results):
            base, data, _ = ov_data[oid]
            oimg, ofuncs = oimgs[oid], ov_results[oid]
            em = emit(oimg, ofuncs, gen, fold_literals=not a.no_fold, abi_calls=not a.exact, hooks=hooks,
                      ns=f"o{oid:03d}_", extern=st, signature=(base, len(data), overlay_hash(data)),
                      log=lambda *x: None)
            emitters.append(em)
            all_funcs += ofuncs
        print(f"overlays: {len(emitters) - 1} translated, {sum(len(e.funcs) for e in emitters[1:])} functions")
    emit_header(gen, emitters, hooks)
    write_image(img, os.path.join(a.out, "nds_image.bin"))
    funcs = all_funcs

    undef = sum(1 for f in funcs for i in f.insns.values() if i.kind == "undef")
    with open(os.path.join(a.out, "report.txt"), "w") as r:
        r.write(f"entry {img.entry:08x} {'thumb' if img.entry_thumb else 'arm'}\n")
        for s in img.segments:
            r.write(f"segment {s.name} {s.base:08x}-{s.end:08x}\n")
        r.write(f"functions {len(funcs)} (arm {sum(not f.thumb for f in funcs)}, "
                f"thumb {sum(f.thumb for f in funcs)})\n")
        r.write(f"instructions {sum(len(f.insns) for f in funcs)}, undecodable reached {undef}\n")
        for oid, addr, size, bss in getattr(img, "overlays", []):
            r.write(f"overlay {oid} {addr:08x} size {size:#x} bss {bss:#x}\n")
        for f in funcs:
            for note in f.notes:
                r.write(f"note {f.cname}: {note}\n")
    print(f"done: {len(funcs)} functions -> {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
