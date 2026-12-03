"""Thumb (ARMv5TE) decoder: every 16-bit format is mapped onto the ARM IR.

Thumb data-processing instructions always set the flags except the high-register
ADD/MOV and the SP/PC-relative address forms, exactly as on the ARM946E-S.
The BL/BLX prefix+suffix pair is decoded as one 4-byte instruction.
"""
from .insn import Insn, COND_AL, PC, LR, SP

_ALU = ["and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror",
        "tst", "neg", "cmp", "cmn", "orr", "mul", "bic", "mvn"]


def _sext(v, bits):
    m = 1 << (bits - 1)
    return (v ^ m) - m


def decode_thumb(h, addr, h2=None):
    """h: halfword at addr; h2: the following halfword (for BL/BLX pairs) or None."""
    T = lambda kind, isz=2, cond=COND_AL, **f: Insn(addr, isz, True, kind, cond, h, f)
    dp = lambda op, rd, rn, op2, s=True: T("dp", op=op, s=s, rd=rd, rn=rn, op2=op2)
    top = h >> 11

    # Format 1/2: shifts by immediate, add/sub 3-operand
    if top < 3:
        rd, rs, amt = h & 7, (h >> 3) & 7, (h >> 6) & 31
        return dp("mov", rd, 0, ("regimm", rs, top, amt))
    if top == 3:
        rd, rs, rn = h & 7, (h >> 3) & 7, (h >> 6) & 7
        op = "sub" if h & 0x200 else "add"
        op2 = ("imm", rn, None) if h & 0x400 else ("regimm", rn, 0, 0)
        return dp(op, rd, rs, op2)
    # Format 3: mov/cmp/add/sub imm8
    if top < 8:
        rd, imm = (h >> 8) & 7, h & 0xFF
        op = ["mov", "cmp", "add", "sub"][top - 4]
        return dp(op, rd, rd, ("imm", imm, None))
    # Format 4: ALU
    if (h >> 10) == 0x10:
        op = _ALU[(h >> 6) & 15]
        rd, rs = h & 7, (h >> 3) & 7
        if op in ("lsl", "lsr", "asr", "ror"):
            return dp("mov", rd, 0, ("regreg", rd, ["lsl", "lsr", "asr", "ror"].index(op), rs))
        if op == "neg":
            return dp("rsb", rd, rs, ("imm", 0, None))
        if op == "mul":
            return T("mul", op="mul", s=True, rd=rd, rs=rd, rm=rs, ra=0)
        return dp(op, rd, rd, ("regimm", rs, 0, 0))
    # Format 5: hi-register ops / BX / BLX
    if (h >> 10) == 0x11:
        op = (h >> 8) & 3
        rd = (h & 7) | ((h >> 4) & 8)
        rs = (h >> 3) & 15
        if op == 0:
            return dp("add", rd, rd, ("regimm", rs, 0, 0), s=False)
        if op == 1:
            return dp("cmp", rd, rd, ("regimm", rs, 0, 0))
        if op == 2:
            return dp("mov", rd, 0, ("regimm", rs, 0, 0), s=False)
        return T("bx", rm=rs, link=bool(h & 0x80))
    # Format 6: PC-relative load
    if top == 9:
        rd = (h >> 8) & 7
        a = ((addr + 4) & ~3) + (h & 0xFF) * 4
        return T("mem", load=True, size=4, signed=False, rn=PC, rd=rd, off=("imm", 0),
                 pre=True, up=True, wb=False, abs=a & 0xFFFFFFFF)
    # Format 7/8: register offset
    if (h >> 12) == 5:
        ro, rb, rd = (h >> 6) & 7, (h >> 3) & 7, h & 7
        off = ("reg", ro, 0, 0)
        if h & 0x200:
            sub = (h >> 10) & 3   # strh, ldrsb, ldrh, ldrsh
            load, size, signed = [(False, 2, False), (True, 1, True), (True, 2, False), (True, 2, True)][sub]
        else:
            sub = (h >> 10) & 3   # str, strb, ldr, ldrb
            load, size, signed = [(False, 4, False), (False, 1, False), (True, 4, False), (True, 1, False)][sub]
        return T("mem", load=load, size=size, signed=signed, rn=rb, rd=rd, off=off, pre=True, up=True, wb=False)
    # Format 9: imm offset word/byte
    if (h >> 13) == 3:
        byte = bool(h & 0x1000)
        load = bool(h & 0x800)
        imm = (h >> 6) & 31
        return T("mem", load=load, size=1 if byte else 4, signed=False, rn=(h >> 3) & 7, rd=h & 7,
                 off=("imm", imm if byte else imm * 4), pre=True, up=True, wb=False)
    # Format 10: halfword imm
    if (h >> 12) == 8:
        return T("mem", load=bool(h & 0x800), size=2, signed=False, rn=(h >> 3) & 7, rd=h & 7,
                 off=("imm", ((h >> 6) & 31) * 2), pre=True, up=True, wb=False)
    # Format 11: SP-relative
    if (h >> 12) == 9:
        return T("mem", load=bool(h & 0x800), size=4, signed=False, rn=SP, rd=(h >> 8) & 7,
                 off=("imm", (h & 0xFF) * 4), pre=True, up=True, wb=False)
    # Format 12: address from PC / SP
    if (h >> 12) == 10:
        rd, imm = (h >> 8) & 7, (h & 0xFF) * 4
        if h & 0x800:
            return dp("add", rd, SP, ("imm", imm, None), s=False)
        return dp("mov", rd, 0, ("imm", (((addr + 4) & ~3) + imm) & 0xFFFFFFFF, None), s=False)
    # Format 13: add offset to SP
    if (h >> 8) == 0xB0:
        imm = (h & 0x7F) * 4
        return dp("sub" if h & 0x80 else "add", SP, SP, ("imm", imm, None), s=False)
    # Format 14: push/pop
    if (h >> 12) == 11 and ((h >> 9) & 3) == 2:
        regs = [r for r in range(8) if h & (1 << r)]
        if h & 0x800:
            if h & 0x100:
                regs.append(PC)
            return T("block", load=True, rn=SP, regs=regs, mode="ia", wb=True, sbit=False)
        if h & 0x100:
            regs.append(LR)
        return T("block", load=False, rn=SP, regs=regs, mode="db", wb=True, sbit=False)
    # Format 15: ldmia/stmia
    if (h >> 12) == 12:
        rb = (h >> 8) & 7
        regs = [r for r in range(8) if h & (1 << r)]
        load = bool(h & 0x800)
        # ARMv5: LDMIA with the base in the list does not write back
        wb = not (load and rb in regs)
        return T("block", load=load, rn=rb, regs=regs, mode="ia", wb=wb, sbit=False)
    # Format 16/17: conditional branch, SWI
    if (h >> 12) == 13:
        c = (h >> 8) & 15
        if c == 15:
            return T("swi", num=h & 0xFF, comment=h & 0xFF)
        if c == 14:
            return T("undef")
        return T("b", cond=c, target=(addr + 4 + (_sext(h & 0xFF, 8) << 1)) & 0xFFFFFFFF,
                 link=False, exchange=False)
    # Format 18: unconditional branch
    if top == 0x1C:
        return T("b", target=(addr + 4 + (_sext(h & 0x7FF, 11) << 1)) & 0xFFFFFFFF, link=False, exchange=False)
    # Format 19: BL / BLX prefix + suffix
    if top == 0x1E:
        if h2 is None or (h2 >> 11) not in (0x1F, 0x1D):
            return T("undef")
        hi = _sext(h & 0x7FF, 11) << 12
        lo = (h2 & 0x7FF) << 1
        target = (addr + 4 + hi + lo) & 0xFFFFFFFF
        exchange = (h2 >> 11) == 0x1D
        if exchange:
            target &= ~3
        ins = T("b", isz=4, target=target, link=True, exchange=exchange)
        ins.raw = h | (h2 << 16)
        return ins
    return T("undef")
