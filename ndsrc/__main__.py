"""ndsrc command line.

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
from .backend_c import emit
from .nds import load_rom, write_image
from .symbols import load_symbols


def _int(s):
    return int(s, 0)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="ndsrc", description="DS ARM9 static recompiler (to C, for the PSP)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("rom", "raw"):
        p = sub.add_parser(name)
        p.add_argument("input")
        p.add_argument("-o", "--out", required=True)
        p.add_argument("--symbols", action="append", default=[], help="ds-decomp symbols.txt or plain seed list")
        p.add_argument("--seeds", action="append", default=[], help="alias of --symbols")
        p.add_argument("--no-scan", action="store_true", help="do not seed functions from literal-pool pointers")
        p.add_argument("--no-fold", action="store_true", help="do not fold literal-pool loads into constants")
        p.add_argument("--exact", action="store_true",
                       help="do not assume the ARM calling convention (full register write-back at every call)")
        if name == "raw":
            p.add_argument("--base", type=_int, required=True)
            p.add_argument("--entry", type=_int)
            p.add_argument("--thumb", action="store_true")
    a = ap.parse_args(argv)

    if a.cmd == "rom":
        img = load_rom(a.input)
    else:
        with open(a.input, "rb") as f:
            img = Image.raw(f.read(), a.base, a.entry, a.thumb)
        img.overlays = []

    seeds, names = set(), {}
    for p in a.symbols + a.seeds:
        s, n = load_symbols(p)
        seeds |= {k for k in s if img.is_code(k[0])}
        names.update(n)
    if seeds:
        print(f"{len(seeds)} seeds from symbol files")

    funcs = discover(img, seeds=seeds, names=names, scan_pointers=not a.no_scan)
    gen = os.path.join(a.out, "gen")
    emit(img, funcs, gen, fold_literals=not a.no_fold, abi_calls=not a.exact)
    write_image(img, os.path.join(a.out, "nds_image.bin"))

    undef = sum(1 for f in funcs for i in f.insns.values() if i.kind == "undef")
    with open(os.path.join(a.out, "report.txt"), "w") as r:
        r.write(f"entry {img.entry:08x} {'thumb' if img.entry_thumb else 'arm'}\n")
        for s in img.segments:
            r.write(f"segment {s.name} {s.base:08x}-{s.end:08x}\n")
        r.write(f"functions {len(funcs)} (arm {sum(not f.thumb for f in funcs)}, "
                f"thumb {sum(f.thumb for f in funcs)})\n")
        r.write(f"instructions {sum(len(f.insns) for f in funcs)}, undecodable reached {undef}\n")
        for oid, addr, size, bss in getattr(img, "overlays", []):
            r.write(f"overlay {oid} {addr:08x} size {size:#x} bss {bss:#x} (not translated)\n")
        for f in funcs:
            for note in f.notes:
                r.write(f"note {f.cname}: {note}\n")
    print(f"done: {len(funcs)} functions -> {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
