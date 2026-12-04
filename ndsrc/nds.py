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
    ov_info, ov_data = [], {}
    for oid, ov in sorted(overlays.items()):
        ov_info.append((oid, ov.ramAddress, len(ov.data), ov.bssSize))
        sinit = []
        for a in range(ov.staticInitStart, ov.staticInitEnd, 4):
            off = a - ov.ramAddress
            if 0 <= off <= len(ov.data) - 4:
                v = struct.unpack_from("<I", ov.data, off)[0]
                if v:
                    sinit.append(v)
        ov_data[oid] = (ov.ramAddress, bytes(ov.data), sinit)
    if overlays:
        log(f"  {len(overlays)} ARM9 overlays")
    img = Image(segs, entry, False)
    img.title, img.game_code, img.overlays, img.overlay_data = title, code, ov_info, ov_data
    # What the runtime loads is the ARM9 binary as the BIOS leaves it in RAM: one block
    # at its load address, decompressed (so its "compressed end" field is 0), with the
    # autoload blocks still in their storage area. crt0 copies them to ITCM/DTCM itself;
    # loading them pre-placed would be undone by that copy.
    # Binaries without SDK module parameters (homebrew, tests) have no autoload blocks:
    # the pre-placed segments are already the boot image.
    try:
        img.boot_segments = [Segment(rom.arm9RamAddress, arm9.save(compress=False), "arm9-boot")]
    except (TypeError, ValueError):
        img.boot_segments = None
    return img


def write_image(img, path):
    """NDSI v1 container read by hle/core/boot.c."""
    segs = getattr(img, "boot_segments", None) or img.segments
    with open(path, "wb") as f:
        f.write(b"NDSI")
        f.write(struct.pack("<III", 1, img.entry | (1 if img.entry_thumb else 0), len(segs)))
        for s in segs:
            f.write(struct.pack("<II", s.base, len(s.data)))
            f.write(s.data)


def overlay_hash(data, n=64):
    """Must match nds_ovl_hash() in runtime/nds_rt.h (FNV-1a over the first n bytes)."""
    h = 2166136261
    for b in data[:n]:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h
