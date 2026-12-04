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
    if k == "mem" and not ins["load"]:
        if ins["wb"] and ins["rn"] != PC and "abs" not in ins.f:
            regs[ins["rn"]] = None
        return None   # stores do not change registers (memory is not tracked)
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


# For a guard `cmp x, #k` followed by B<cond> to elsewhere, the jump is reached when
# <cond> is false; a conditional jump itself runs when its <cond> is true.
# Each entry: cond -> (signed, relation that holds for x) when the condition is TRUE.
_REL = {0: (False, "=="), 1: (False, "!="), 2: (False, ">="), 3: (False, "<"), 8: (False, ">"),
        9: (False, "<="), 10: (True, ">="), 11: (True, "<"), 12: (True, ">"), 13: (True, "<=")}
_NEG = {"==": "!=", "!=": "==", ">=": "<", "<": ">=", ">": "<=", "<=": ">"}


def _index_range(window, jump):
    """Bounds on the index register from every compare that guards the jump.
    Returns (reg, lo, hi, index of the last compare in window) or None."""
    from ..analysis.liveness import uses_defs
    cons = {}          # reg -> list of (signed, rel, k)
    last_cmp = {}
    stale = set()      # registers redefined since their constraints were recorded
    cur = None         # (reg, k) of the most recent compare
    for i, p in enumerate(window + [jump]):
        is_jump = p is jump
        if p.kind == "dp" and p["op"] == "cmp" and p["op2"][0] == "imm" and p.cond == COND_AL:
            r = p["rn"]
            if r in stale:
                cons.pop(r, None)
                stale.discard(r)
            cur = (r, p["op2"][1])
            last_cmp[r] = i
            continue
        if cur is not None and p.cond in _REL and (p.kind == "b" or is_jump):
            sig, rel = _REL[p.cond]
            if not is_jump and not p.f.get("toward"):
                rel = _NEG[rel]
            if cur[0] not in stale:
                cons.setdefault(cur[0], []).append((sig, rel, cur[1]))
            if p.kind == "b":
                continue
        if not is_jump:
            _, d, md = uses_defs(p, None)
            stale |= (d | md) & set(range(15))
            if cur is not None and (cur[0] in (d | md) or p.kind not in ("dp", "mem", "mul", "clz")
                                    or (p.kind == "dp" and p["s"])):
                cur = None   # the compared value or the flags changed
    for reg in sorted(cons, key=lambda r: -last_cmp.get(r, -1)):   # closest compare first
        cs = cons[reg]
        lo, hi = 0, None
        for sig, rel, k in cs:
            if rel == "<=":
                hi = k if hi is None else min(hi, k)
            elif rel == "<":
                hi = k - 1 if hi is None else min(hi, k - 1)
            elif rel == ">=":
                lo = max(lo, k)
            elif rel == ">":
                lo = max(lo, k + 1)
        # unsigned compares bound below by 0 implicitly; signed need an explicit lower bound
        if hi is not None and (any(not sg for sg, r, _ in cs if r in ("<", "<=")) or
                               any(r in (">=", ">") for _, r, _ in cs)):
            return reg, lo, hi, last_cmp[reg]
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
            # `cmp rI, #n; bls table; b default; table: ...`: the guard branches over the
            # default jump towards the table, so keep looking back past it
            q = decode_at(image, a - step, ins.thumb)
            if (not p["link"] and q is not None and q.kind == "b" and q.cond != COND_AL
                    and not q["link"] and q["target"] == p.next and q.next == p.addr):
                q.f["toward"] = True
                window.insert(0, q)
                a -= 2 * step
                continue
            break
        if p.cond == COND_AL and (p.kind == "bx" or (p.kind == "block" and p["load"] and PC in p["regs"])):
            break   # previous function's return
        window.insert(0, p)
        a -= step
    rng = _index_range(window, ins)
    if rng is None:
        return None
    idx, lo, hi, ci = rng
    count = hi - lo + 1
    if count <= 0 or count > max_cases:
        return None
    targets = set()
    for i in range(lo, hi + 1):
        regs = {}
        for p in window[:ci]:
            _step(image, regs, p)
        regs[idx] = i & M32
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
