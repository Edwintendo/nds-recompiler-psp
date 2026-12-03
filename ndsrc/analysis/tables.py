"""Switch / jump-table recovery by bounded evaluation.

Compilers lower `switch` in many ways (mwcc `addls pc,pc,rN,lsl #2` + branch slots,
clang/gcc `ldr pc,[rT,rN,lsl #2]` + address table, Thumb byte/halfword offset tables
with `add pc, rN`). Instead of matching each shape, we:

  1. walk back from the computed jump to a `cmp rX, #N` that bounds the index
     (through a conditional branch to the default case, or a conditional jump);
  2. for every index value, evaluate the straight-line code before the jump with
     rX = value (registers not derivable are unknown), reading tables from the image;
  3. accept the result only if every index gives a known target inside the function's
     instruction set (same ARM/Thumb state).

The returned targets are guest addresses; the back-end switches on the computed target.
"""
from ..arm.insn import COND_AL, PC

M32 = 0xFFFFFFFF
WINDOW = 16


def _shift(v, sh, amt, c=0):
    if v is None:
        return None
    if sh == 0:
        return (v << amt) & M32
    if sh == 1:
        return 0 if amt == 0 else v >> amt
    if sh == 2:
        a = 32 if amt == 0 else amt
        sv = v - (1 << 32) if v & 0x80000000 else v
        return (sv >> min(a, 31)) & M32
    if amt == 0:
        return None  # RRX depends on C
    return ((v >> amt) | (v << (32 - amt))) & M32


def _rd(regs, r, ins):
    return ins.pc_read if r == PC else regs.get(r)


def _op2(regs, ins, o):
    if o[0] == "imm":
        return o[1]
    if o[0] == "regimm":
        return _shift(_rd(regs, o[1], ins), o[2], o[3])
    v, s = _rd(regs, o[1], ins), _rd(regs, o[3], ins)
    if v is None or s is None:
        return None
    s &= 0xFF
    if s == 0:
        return v
    return _shift(v, o[2], s) if s < 32 else None


def _dp(op, a, b):
    if b is None or (a is None and op not in ("mov", "mvn")):
        return None
    return {
        "and": lambda: a & b, "eor": lambda: a ^ b, "sub": lambda: a - b, "rsb": lambda: b - a,
        "add": lambda: a + b, "orr": lambda: a | b, "mov": lambda: b, "bic": lambda: a & ~b,
        "mvn": lambda: ~b,
    }.get(op, lambda: None)()


def _load(image, a, size, signed):
    if a is None:
        return None
    if size == 4:
        if a & 3:
            return None
        return image.r32(a)
    if size == 2:
        v = image.r16(a & ~1)
        if v is None:
            return None
        return (v - 0x10000) & M32 if signed and v & 0x8000 else v
    s = image.seg(a)
    if s is None:
        return None
    v = s.data[a - s.base]
    return (v - 0x100) & M32 if signed and v & 0x80 else v


def _step(image, regs, ins):
    """Evaluate one instruction. Returns the PC value it writes (or None)."""
    k = ins.kind
    if k == "dp":
        op = ins["op"]
        if op in ("tst", "teq", "cmp", "cmn"):
            return None
        a = _rd(regs, ins["rn"], ins)
        v = _dp(op, a, _op2(regs, ins, ins["op2"]))
        v = None if v is None else v & M32
        if ins.cond != COND_AL and ins["rd"] != PC:
            regs[ins["rd"]] = None
            return None
        if ins["rd"] == PC:
            return ("dp", v)
        regs[ins["rd"]] = v
        return None
    if k == "mem" and ins["load"] and ins["size"] != 8:
        if "abs" in ins.f:
            ea = ins["abs"]
        else:
            base = _rd(regs, ins["rn"], ins)
            o = ins["off"]
            off = o[1] if o[0] == "imm" else _shift(_rd(regs, o[1], ins), o[2], o[3])
            if base is None or off is None:
                ea = None
            else:
                ea = (base + off if ins["up"] else base - off) & M32
                if not ins["pre"]:
                    ea = base
            if ins["wb"] and ins["rn"] != PC:
                regs[ins["rn"]] = None
        v = _load(image, ea, ins["size"], ins["signed"])
        if ins["rd"] == PC:
            return ("ld", v)
        regs[ins["rd"]] = None if ins.cond != COND_AL else v
        return None
    if k == "bx":
        return ("bx", _rd(regs, ins["rm"], ins))
    # anything else: clobber what it may write
    for key in ("rd", "rdlo", "rdhi"):
        if key in ins.f and isinstance(ins.f[key], int):
            regs[ins.f[key]] = None
    if k == "block" and ins["load"]:
        for r in ins["regs"]:
            regs[r] = None
    if k in ("block",) and ins["wb"]:
        regs[ins["rn"]] = None
    if k in ("swi", "b", "mrs", "msr", "cp"):
        for r in range(15):
            regs[r] = None
    return None


def recover_table(ins, image, decode_at, max_cases=1024):
    """Returns the sorted list of distinct target addresses, or None."""
    step = 2 if ins.thumb else 4
    window = []
    a = ins.addr - step
    while len(window) < WINDOW:
        p = decode_at(image, a, ins.thumb)
        if p is None or p.next != (window[0].addr if window else ins.addr):
            break
        if p.kind == "b" and p.cond == COND_AL:
            break
        window.insert(0, p)
        a -= step
    # find the bounding compare
    for ci in range(len(window) - 1, -1, -1):
        c = window[ci]
        if c.kind == "dp" and c["op"] == "cmp" and c["op2"][0] == "imm" and c.cond == COND_AL:
            break
    else:
        return None
    idx, n = c["rn"], c["op2"][1]
    guards = [p.cond for p in window[ci + 1:] if p.kind == "b" and p.cond != COND_AL] + \
             ([ins.cond] if ins.cond != COND_AL else [])
    if not guards:
        return None
    g = guards[0]
    if g in (8, 9):        # hi -> default / ls -> table: 0..n
        count = n + 1
    elif g in (2, 3):      # cs -> default / cc -> table: 0..n-1
        count = n
    else:
        return None
    if count <= 0 or count > max_cases:
        return None
    targets = set()
    for i in range(count):
        regs = {}
        for p in window[:ci]:
            _step(image, regs, p)
        regs[idx] = i
        for p in window[ci + 1:]:
            if p.kind == "b":
                continue
            _step(image, regs, p)
        r = _step(image, regs, ins)
        if r is None or r[1] is None:
            return None
        kind, v = r
        if kind == "dp":
            t, th = (v & ~1, True) if ins.thumb else (v & ~3, False)
        else:
            t, th = v & ~1, bool(v & 1)
            if not th:
                t &= ~3
        if th != ins.thumb or not image.is_code(t):
            return None
        targets.add(t)
    return sorted(targets)
