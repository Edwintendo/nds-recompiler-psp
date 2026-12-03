"""Load the ARM9 side of a .nds ROM into an Image.

ndspy does the format work: header, BLZ decompression of the static module, and the
autoload sections (code copied to ITCM/DTCM at boot). Every section becomes a code
segment at its run-time address, so code that runs from ITCM is translated at the
address it actually executes from.

Overlays are listed but not translated yet: several overlays share the same address
range, so they need per-overlay function namespaces and an HLE of the overlay loader
(see docs/ROADMAP.md).
"""
import struct

from .image import Image, Segment


def load_rom(path, log=print):
    import ndspy.rom
    rom = ndspy.rom.NintendoDSRom.fromFile(path)
    arm9 = rom.loadArm9()
    segs = []
    for i, sec in enumerate(arm9.sections):
        if not sec.data:
            continue
        name = "arm9" if i == 0 else f"autoload{i}"
        segs.append(Segment(sec.ramAddress, sec.data, name))
        log(f"  {name:10s} {sec.ramAddress:08x}-{sec.ramAddress + len(sec.data):08x} bss {sec.bssSize:#x}")
    title = rom.name.decode("ascii", "replace").rstrip("\0")
    code = rom.idCode.decode("ascii", "replace")
    entry = rom.arm9EntryAddress
    log(f"ROM {title!r} [{code}] ARM9 entry {entry:08x}")
    overlays = rom.loadArm9Overlays()
    ov_info = []
    for oid, ov in sorted(overlays.items()):
        ov_info.append((oid, ov.ramAddress, len(ov.data), ov.bssSize))
    if overlays:
        log(f"  {len(overlays)} ARM9 overlays (not translated in this version)")
    img = Image(segs, entry, False)
    img.title, img.game_code, img.overlays = title, code, ov_info
    return img


def write_image(img, path):
    """NDSI v1 container read by hle/core/boot.c."""
    with open(path, "wb") as f:
        f.write(b"NDSI")
        f.write(struct.pack("<III", 1, img.entry | (1 if img.entry_thumb else 0), len(img.segments)))
        for s in img.segments:
            f.write(struct.pack("<II", s.base, len(s.data)))
            f.write(s.data)
