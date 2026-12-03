"""ARMv5TE (ARM946E-S) instruction decoder: 32-bit ARM state.

Covers everything a DS ARM9 game built with mwcc / gcc normally contains. Anything
that is not understood becomes kind 'undef'; the back-end turns it into a runtime
call that stops with the address and the raw word, so the translator itself never
fails on odd data that discovery happened to reach.
"""
from .insn import Insn, DP_OPS, COND_AL, PC


def _ror(v, n):
    n &= 31
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF if n else v


def _sext(v, bits):
    m = 1 << (bits - 1)
    return (v ^ m) - m


def decode_arm(word, addr):
    w = word
    cond = w >> 28
    I = lambda kind, **f: Insn(addr, 4, False, kind, cond if cond != 15 else COND_AL, w, f)

    if cond == 15:
        if (w >> 25) & 7 == 5:  # BLX <imm>: always switches to Thumb
            off = _sext(w & 0xFFFFFF, 24) << 2
            h = (w >> 24) & 1
            return I("b", target=(addr + 8 + off + (h << 1)) & 0xFFFFFFFF, link=True, exchange=True)
        if (w & 0x0D70F000) == 0x0550F000:  # PLD
            return I("nop")
        return I("undef")

    op = (w >> 25) & 7
    rn = (w >> 16) & 15
    rd = (w >> 12) & 15
    rs = (w >> 8) & 15
    rm = w & 15

    if op == 0:
        if (w & 0x0FFFFFD0) == 0x012FFF10:
            return I("bx", rm=rm, link=bool(w & 0x20))
        if (w & 0x0FFF0FF0) == 0x016F0F10:
            return I("clz", rd=rd, rm=rm)
        if (w & 0x0F9000F0) == 0x01000050:
            return I("dsp", op=["qadd", "qsub", "qdadd", "qdsub"][(w >> 21) & 3], rd=rd, rm=rm, rn=rn)
        if (w & 0x0F900090) == 0x01000080:
            sub = (w >> 21) & 3
            x, y = (w >> 5) & 1, (w >> 6) & 1
            # dsp multiply field layout: rd=16-19, accumulate rn=12-15, rs=8-11, rm=0-3
            if sub == 0:
                return I("dsp", op="smlaxy", rd=rn, ra=rd, rs=rs, rm=rm, x=x, y=y)
            if sub == 1:
                return I("dsp", op="smulwy" if x else "smlawy", rd=rn, ra=rd, rs=rs, rm=rm, y=y)
            if sub == 2:
                return I("dsp", op="smlalxy", rdhi=rn, rdlo=rd, rs=rs, rm=rm, x=x, y=y)
            return I("dsp", op="smulxy", rd=rn, rs=rs, rm=rm, x=x, y=y)
        if (w & 0x0FC000F0) == 0x00000090:
            return I("mul", op="mla" if w & (1 << 21) else "mul", s=bool(w & (1 << 20)),
                     rd=rn, ra=rd, rs=rs, rm=rm)
        if (w & 0x0F8000F0) == 0x00800090:
            signed = bool(w & (1 << 22))
            acc = bool(w & (1 << 21))
            name = ("s" if signed else "u") + ("mlal" if acc else "mull")
            return I("mul", op=name, s=bool(w & (1 << 20)), rdhi=rn, rdlo=rd, rs=rs, rm=rm)
        if (w & 0x0FB00FF0) == 0x01000090:
            return I("swp", byte=bool(w & (1 << 22)), rd=rd, rm=rm, rn=rn)
        if (w & 0x90) == 0x90 and (w & 0x60):
            P, U, Ib, W, L = [(w >> b) & 1 for b in (24, 23, 22, 21, 20)]
            sh = (w >> 5) & 3
            off = ("imm", ((w >> 4) & 0xF0) | (w & 15)) if Ib else ("reg", rm, 0, 0)
            if L:
                size, signed = {1: (2, False), 2: (1, True), 3: (2, True)}[sh]
                load = True
            else:
                if sh == 1:
                    size, signed, load = 2, False, False
                else:
                    size, signed, load = 8, False, sh == 2   # LDRD / STRD
                    if rd & 1 or rd == 14:
                        return I("undef")
            return _mem(I, load, size, signed, rn, rd, off, P, U, W, addr)
        if (w & 0x0FBF0FFF) == 0x010F0000:
            return I("mrs", rd=rd, spsr=bool(w & (1 << 22)))
        if (w & 0x0FB0FFF0) == 0x0120F000:
            return I("msr", spsr=bool(w & (1 << 22)), mask=(w >> 16) & 15, src=("reg", rm))
        if (w & 0x01900000) == 0x01000000:
            return I("undef")  # TST/TEQ/CMP/CMN without S: other misc space
        if w & 0x10:
            if w & 0x80:
                return I("undef")
            op2 = ("regreg", rm, (w >> 5) & 3, rs)
        else:
            op2 = ("regimm", rm, (w >> 5) & 3, (w >> 7) & 31)
        return I("dp", op=DP_OPS[(w >> 21) & 15], s=bool(w & (1 << 20)), rd=rd, rn=rn, op2=op2)

    if op == 1:
        if (w & 0x0FB0F000) == 0x0320F000:
            rot = (w >> 8) & 15
            return I("msr", spsr=bool(w & (1 << 22)), mask=(w >> 16) & 15,
                     src=("imm", _ror(w & 0xFF, rot * 2)))
        if (w & 0x01900000) == 0x01000000:
            return I("undef")
        rot = (w >> 8) & 15
        val = _ror(w & 0xFF, rot * 2)
        op2 = ("imm", val, (val >> 31) if rot else None)
        return I("dp", op=DP_OPS[(w >> 21) & 15], s=bool(w & (1 << 20)), rd=rd, rn=rn, op2=op2)

    if op in (2, 3):
        if op == 3 and (w & 0x10):
            return I("undef")
        P, U, B, W, L = [(w >> b) & 1 for b in (24, 23, 22, 21, 20)]
        if op == 2:
            off = ("imm", w & 0xFFF)
        else:
            off = ("reg", rm, (w >> 5) & 3, (w >> 7) & 31)
        return _mem(I, bool(L), 1 if B else 4, False, rn, rd, off, P, U, W, addr)

    if op == 4:
        P, U, S, W, L = [(w >> b) & 1 for b in (24, 23, 22, 21, 20)]
        regs = [r for r in range(16) if w & (1 << r)]
        mode = ("i" if U else "d") + ("b" if P else "a")
        return I("block", load=bool(L), rn=rn, regs=regs, mode=mode, wb=bool(W), sbit=bool(S))

    if op == 5:
        off = _sext(w & 0xFFFFFF, 24) << 2
        return I("b", target=(addr + 8 + off) & 0xFFFFFFFF, link=bool(w & (1 << 24)), exchange=False)

    if op == 6:
        return I("undef")  # LDC/STC: no coprocessor with memory transfers on the ARM9

    # op == 7
    if w & (1 << 24):
        return I("swi", num=(w >> 16) & 0xFF, comment=w & 0xFFFFFF)
    if w & 0x10:
        return I("cp", load=bool(w & (1 << 20)), cp=(w >> 8) & 15, opc1=(w >> 21) & 7,
                 rd=rd, crn=rn, crm=rm, opc2=(w >> 5) & 7)
    return I("undef")  # CDP


def _mem(I, load, size, signed, rn, rd, off, P, U, W, addr):
    f = dict(load=load, size=size, signed=signed, rn=rn, rd=rd, off=off,
             pre=bool(P), up=bool(U), wb=bool(W) or not P)
    if rn == PC and off[0] == "imm" and P and not W:
        base = addr + 8
        f["abs"] = (base + off[1] if U else base - off[1]) & 0xFFFFFFFF
    return I("mem", **f)
