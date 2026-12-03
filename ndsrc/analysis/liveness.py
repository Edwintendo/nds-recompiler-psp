"""Register and flag liveness, and ABI classification of functions.

Locations: 0-14 are r0-r14, 16-19 are the N, Z, C, V flags.

Used by the back-end to:
  * drop flag computations nobody reads;
  * shrink the register write-back / reload around direct calls to functions that
    follow the ARM calling convention (AAPCS): such a callee only reads r0-r3, r12,
    r13 and preserves r4-r11, so the caller writes back r0-r3/r12-r14 and reloads only
    what is live after the call among r0-r3, r12 and the flags.

A function is ABI-conforming when nothing in r4-r11 or the flags is live at its entry,
not counting the prologue push that saves callee-saved registers. Indirect calls,
tail calls and returns always use the full write-back, so non-conforming code reached
those ways still sees a correct context.
"""
from ..arm.insn import COND_AL, PC, LR, SP, DP_LOGICAL, DP_NO_RESULT
from .flow import classify, is_return

N, Z, C, V = 16, 17, 18, 19
FLAGS = frozenset((N, Z, C, V))
REGS = frozenset(range(15))
ALL = REGS | FLAGS
CALLEE_SAVED = frozenset(range(4, 12))
ABI_ARGS = frozenset((0, 1, 2, 3, 12, SP))
ABI_CLOBBER = frozenset((0, 1, 2, 3, 12, LR)) | FLAGS

COND_USES = {0: {Z}, 1: {Z}, 2: {C}, 3: {C}, 4: {N}, 5: {N}, 6: {V}, 7: {V},
             8: {C, Z}, 9: {C, Z}, 10: {N, V}, 11: {N, V}, 12: {Z, N, V}, 13: {Z, N, V}}


def _r(r):
    return set() if r == PC else {r}


def _op2_uses(o):
    if o[0] == "imm":
        return set()
    u = _r(o[1])
    if o[0] == "regreg":
        u |= _r(o[3])
    elif o[2] == 3 and o[3] == 0:  # RRX
        u.add(C)
    return u


def _op2_sets_c(o):
    """True: always writes C; False: never; None: maybe (shift by register)."""
    if o[0] == "imm":
        return o[2] is not None
    if o[0] == "regimm":
        return not (o[2] == 0 and o[3] == 0)
    return None


def uses_defs(ins, callee_abi=None):
    """(uses, defs, maydefs) for one instruction. callee_abi: for direct calls, whether the
    callee is ABI-conforming (None = unknown). What a PC write leaves live (return, computed
    jump, table) is added by analyze() from the control-flow class."""
    k = ins.kind
    u, d, md = set(), set(), set()
    if k == "dp":
        op = ins["op"]
        if op not in ("mov", "mvn"):
            u |= _r(ins["rn"])
        u |= _op2_uses(ins["op2"])
        if op in ("adc", "sbc", "rsc"):
            u.add(C)
        if op not in DP_NO_RESULT and ins["rd"] != PC:
            d.add(ins["rd"])
        if ins["s"] or op in DP_NO_RESULT:
            d |= {N, Z}
            if op in DP_LOGICAL:
                sc = _op2_sets_c(ins["op2"])
                if sc:
                    d.add(C)
                elif sc is None:
                    md.add(C)
            else:
                d |= {C, V}
    elif k == "mul":
        u |= _r(ins["rm"]) | _r(ins["rs"])
        if ins["op"] == "mla":
            u |= _r(ins["ra"])
        if ins["op"].endswith("mlal"):
            u |= {ins["rdlo"], ins["rdhi"]}
        d |= {ins["rd"]} if "rd" in ins.f else {ins["rdlo"], ins["rdhi"]}
        if ins["s"]:
            d |= {N, Z}
    elif k == "dsp":
        for key in ("rm", "rs", "rn", "ra"):
            if key in ins.f:
                u |= _r(ins[key])
        if "rdlo" in ins.f:
            u |= {ins["rdlo"], ins["rdhi"]}
            d |= {ins["rdlo"], ins["rdhi"]}
        else:
            d.add(ins["rd"])
    elif k == "clz":
        u |= _r(ins["rm"])
        d.add(ins["rd"])
    elif k == "mem":
        if "abs" not in ins.f:
            u |= _r(ins["rn"])
            if ins["off"][0] == "reg":
                u |= _r(ins["off"][1])
            if ins["wb"]:
                d |= _r(ins["rn"])
        if ins["load"]:
            if ins["rd"] != PC:
                d.add(ins["rd"])
                if ins["size"] == 8:
                    d.add(ins["rd"] + 1)
        else:
            u |= _r(ins["rd"])
            if ins["size"] == 8:
                u |= _r(ins["rd"] + 1)
    elif k == "block":
        u |= _r(ins["rn"])
        if ins["load"]:
            d |= {r for r in ins["regs"] if r != PC}
        else:
            u |= {r for r in ins["regs"] if r != PC}
        if ins["wb"] and not (ins["load"] and ins["rn"] in ins["regs"]):
            d |= _r(ins["rn"])
    elif k == "swp":
        u |= _r(ins["rn"]) | _r(ins["rm"])
        d.add(ins["rd"])
    elif k == "b":
        if ins["link"]:
            d.add(LR)
            if callee_abi:
                u |= ABI_ARGS
                d |= ABI_CLOBBER - {LR}
            else:
                u |= ALL
    elif k == "bx":
        u |= _r(ins["rm"])
        if ins["link"]:
            u |= ALL
            d.add(LR)
    elif k == "mrs":
        u |= FLAGS
        d.add(ins["rd"])
    elif k in ("msr", "swi", "undef"):
        u |= ALL
    elif k == "cp":
        if ins["load"]:
            if ins["rd"] == PC:
                d |= FLAGS
            else:
                d.add(ins["rd"])
        else:
            u |= _r(ins["rd"])
    if ins.cond != COND_AL:
        u |= COND_USES.get(ins.cond, set())
        md |= d
        d = set()
    return u, d, md


def _is_save_push(ins):
    return (ins.kind == "block" and not ins["load"] and ins["rn"] == SP and ins["mode"] == "db"
            and ins["wb"] and ins.cond == COND_AL)


def analyze(fn, image, decode_at, abi_of, falls_through, returns_flags=lambda key: True):
    """Per-instruction live-out sets. abi_of(addr, thumb) -> bool|None for direct callees;
    falls_through(ins) -> whether ins can continue to ins.next; returns_flags(key) -> whether
    callers of that function read the flags it returns with.

    At a return, an ABI-classified function only hands back r0/r1 (results) and SP: the
    callee-saved registers are restored and kept by the caller, the rest are clobbered.
    Registers a function never loads or writes are not written back either, so the
    context keeps their true values for callers that use the full write-back."""
    self_abi = abi_of(fn.addr, fn.thumb)
    ret_live = set(ALL) if not self_abi else {0, 1, SP}   # AAPCS results and the stack
    if self_abi and returns_flags(fn.key):
        ret_live |= FLAGS
    succ = {}
    for a, ins in fn.insns.items():
        s = []
        kind, data = classify(ins, image, decode_at)
        if kind == "goto" and data in fn.insns and (data != fn.addr or data in fn.labels):
            s.append(data)
        elif kind == "ijump" and ins.kind == "dp" and ins["rd"] == PC and ins["rn"] == PC:
            s.extend(b for b in fn.insns if b > a)   # jump into the code that follows
        elif kind == "table":
            s.extend(t for t in data[1] if t in fn.insns)
        if falls_through(ins) and ins.next in fn.insns:
            s.append(ins.next)
        succ[a] = s
    ud = {}
    for a, ins in fn.insns.items():
        cab = None
        if ins.kind == "b" and ins["link"]:
            th = (not ins.thumb) if ins["exchange"] else ins.thumb
            cab = abi_of(ins["target"], th)
        u, d, md = uses_defs(ins, cab)
        kind, data = classify(ins, image, decode_at)
        exit_live = set()
        if kind == "ret":
            exit_live = set(ret_live)
        elif kind in ("ijump", "stop"):
            exit_live = set(ALL)
        elif kind == "goto" and not succ[a]:
            exit_live = _tail_live(abi_of(data, ins.thumb), (data, ins.thumb), ret_live, returns_flags)
        elif falls_through(ins) and ins.next not in fn.insns:
            exit_live = _tail_live(abi_of(ins.next, ins.thumb), (ins.next, ins.thumb), ret_live, returns_flags)
        ud[a] = (u, d, md, exit_live)
    live_in = {a: set() for a in fn.insns}
    live_out = {a: set() for a in fn.insns}
    order = sorted(fn.insns, reverse=True)
    changed = True
    while changed:
        changed = False
        for a in order:
            u, d, md, ex = ud[a]
            out = set(ex)
            for s in succ[a]:
                out |= live_in[s]
            inn = u | (out - d)
            if out != live_out[a] or inn != live_in[a]:
                live_out[a], live_in[a] = out, inn
                changed = True
    return live_in, live_out


def _tail_live(callee_abi, key, ret_live, returns_flags):
    """Tail call: the callee returns straight to our caller."""
    if not callee_abi:
        return set(ALL)
    live = set(ABI_ARGS) | (ret_live & (CALLEE_SAVED | FLAGS))
    if returns_flags(key):
        live |= FLAGS
    return live


def entry_uses(fn, live_in):
    """Locations live at entry that matter for ABI conformance (push saves excluded)."""
    ins = fn.insns.get(fn.addr)
    if ins is None:
        return set(ALL)
    li = set(live_in[fn.addr])
    if _is_save_push(ins):
        # the push reads the callee-saved registers only to save them
        li -= set(ins["regs"]) & CALLEE_SAVED
        li |= {r for r in live_in.get(ins.next, set()) if r in CALLEE_SAVED | FLAGS} if ins.next in live_in else set()
    return li & (CALLEE_SAVED | FLAGS)
