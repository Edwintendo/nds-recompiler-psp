"""Seed / symbol lists.

Two formats are accepted, line by line:
  * ds-decomp `symbols.txt` (used by NSMB-Decomp and other DS decomps):
        func_02000800 kind:function(arm,size=0x10) addr:0x02000800
    only `kind:function` entries are taken; the mode comes from the parenthesis.
  * a plain list:  <address> [arm|thumb] [name]
    an odd address means Thumb.
Comments start with '#'. Returns ({(addr, thumb)}, {(addr, thumb): name}).
"""
import re

_DSD = re.compile(r"^(\S+)\s+kind:function\((\w+)[^)]*\)\s+addr:(0x[0-9a-fA-F]+)")


def load_symbols(path):
    seeds, names = set(), {}
    with open(path) as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            m = _DSD.match(line)
            if m:
                name, mode, addr = m.group(1), m.group(2), int(m.group(3), 16)
                key = (addr & ~1, mode.startswith("thumb"))
                seeds.add(key)
                names[key] = name
                continue
            if "kind:" in line:
                continue  # data symbols etc.
            parts = line.split()
            try:
                addr = int(parts[0], 16)
            except ValueError:
                continue
            thumb = bool(addr & 1)
            if len(parts) > 1 and parts[1] in ("arm", "thumb"):
                thumb = parts[1] == "thumb"
                parts.pop(1)
            key = (addr & ~1, thumb)
            seeds.add(key)
            if len(parts) > 1:
                names[key] = parts[1]
    return seeds, names
