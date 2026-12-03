"""Control-flow classification of a single instruction (shared by discovery and back-end)."""
from ..arm.insn import COND_AL, PC, LR, SP
from .tables import recover_table


def is_return(ins):
    k = ins.kind
    if k == "bx" and not ins["link"] and ins["rm"] == LR:
        return True
    if k == "dp" and ins["op"] == "mov" and ins["rd"] == PC and not ins["s"]:
        o = ins["op2"]
        return o[0] == "regimm" and o[1] == LR and o[2] == 0 and o[3] == 0
    if k == "block" and ins["load"] and PC in ins["regs"] and ins["rn"] == SP and not ins["sbit"]:
        return True
    if (k == "mem" and ins["load"] and ins["rd"] == PC and ins["rn"] == SP and not ins["pre"]
            and ins["off"] == ("imm", 4) and ins["up"]):
        return True
    return False


def writes_pc(ins):
    k = ins.kind
    if k == "dp":
        return ins["rd"] == PC and ins["op"] not in ("tst", "teq", "cmp", "cmn")
    if k == "mem":
        return ins["load"] and ins["rd"] == PC
    if k == "block":
        return ins["load"] and PC in ins["regs"]
    if k == "bx":
        return True
    return False


def jump_table(ins, image, decode_at):
    """mwcc/gcc ARM switch: `cmp rM,#N ; addls pc,pc,rM,lsl #2 ; b default ; b case0 ...`.
    Returns (rm, [slot addresses]) or None."""
    if ins.thumb or ins.kind != "dp" or ins["op"] != "add" or ins["rd"] != PC or ins["rn"] != PC:
        return None
    o = ins["op2"]
    if o[0] != "regimm" or o[2] != 0 or o[3] != 2 or ins.cond != 9:   # ADDLS
        return None
    prev = decode_at(image, ins.addr - 4, False)
    if not prev or prev.kind != "dp" or prev["op"] != "cmp" or prev["rn"] != o[1] or prev["op2"][0] != "imm":
        return None
    n = prev["op2"][1]
    if n > 4096:
        return None
    slots = [ins.addr + 8 + 4 * i for i in range(n + 1)]
    for s in slots:
        e = decode_at(image, s, False)
        if e is None or e.kind != "b" or e.cond != COND_AL or e["link"]:
            return None
    return o[1], slots


def is_call_pattern(ins, image, decode_at):
    """ARM `mov lr, pc` right before a computed jump: an indirect call that returns to ins.next."""
    if ins.thumb:
        return False
    p = decode_at(image, ins.addr - 4, False)
    return (p is not None and p.kind == "dp" and p["op"] == "mov" and p["rd"] == LR and not p["s"]
            and p["op2"][0] == "regimm" and p["op2"][1] == PC and p["op2"][3] == 0 and p.cond == COND_AL)


def is_pc_relative_jump(ins):
    """`add pc, pc, ...` (or sub) that is not a recovered table: a jump into the code that
    follows, as in unrolled loops (mwcc's division routines)."""
    return (ins.kind == "dp" and ins["rd"] == PC and ins["rn"] == PC and ins["op"] in ("add", "sub")
            and ins["op2"][0] != "imm" and not ins["s"])


def classify(ins, image, decode_at):
    """Returns (kind, data). kinds:
    seq, goto(target), call(target, thumb), ret, icall, ijump, table(rm, slots), stop."""
    k = ins.kind
    if k == "b":
        t = ins["target"]
        if ins["link"]:
            tthumb = (not ins.thumb) if ins["exchange"] else ins.thumb
            return "call", (t, tthumb)
        return "goto", t
    if k == "bx" and ins["link"]:
        return "icall", None
    if is_return(ins):
        return "ret", None
    if writes_pc(ins):
        cache = image.__dict__.setdefault("_table_cache", {})
        key = (ins.addr, ins.thumb)
        if key not in cache:
            jt = jump_table(ins, image, decode_at)
            if jt is None:
                t = recover_table(ins, image, decode_at)
                jt = (None, t) if t else None
            cache[key] = jt
        if cache[key]:
            return "table", cache[key]
        return "ijump", None
    if k == "undef":
        return "stop", None
    return "seq", None
