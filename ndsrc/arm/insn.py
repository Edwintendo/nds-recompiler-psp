"""Shared instruction representation for ARM and Thumb.

Thumb instructions are decoded into the same IR as their ARM equivalents, so the
analyses and the C back-end only deal with one instruction set. Fields that only
make sense for one kind live in `f` (a plain dict) to keep the class small.

Operand-2 forms used by kind 'dp' (data processing):
  ('imm', value, carry)        carry: 0/1 shifter carry-out, or None (C unchanged)
  ('regimm', rm, shtype, amt)  ARM immediate-shift encoding: amt 0 means
                               LSL #0 / LSR #32 / ASR #32 / RRX
  ('regreg', rm, shtype, rs)   shift amount taken from the low byte of rs
"""
from dataclasses import dataclass, field

COND_AL = 14
COND_NAMES = ["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
              "hi", "ls", "ge", "lt", "gt", "le", "", "nv"]

DP_OPS = ["and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc",
          "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn"]
DP_LOGICAL = {"and", "eor", "tst", "teq", "orr", "mov", "bic", "mvn"}
DP_NO_RESULT = {"tst", "teq", "cmp", "cmn"}
DP_NO_RN = {"mov", "mvn"}

SHIFTS = ["lsl", "lsr", "asr", "ror"]

PC, LR, SP = 15, 14, 13


@dataclass
class Insn:
    addr: int
    size: int            # 2 or 4 bytes
    thumb: bool
    kind: str            # dp, mul, dsp, clz, mem, block, swp, b, bx, swi, mrs, msr, cp, nop, undef
    cond: int = COND_AL
    raw: int = 0
    f: dict = field(default_factory=dict)

    @property
    def next(self):
        return self.addr + self.size

    @property
    def pc_read(self):
        """Value an instruction sees when it reads r15 as an operand."""
        return self.addr + (4 if self.thumb else 8)

    def __getitem__(self, k):
        return self.f[k]

    def get(self, k, d=None):
        return self.f.get(k, d)

    def __repr__(self):
        c = COND_NAMES[self.cond]
        return f"<{self.addr:08x}{'T' if self.thumb else 'A'} {self.kind}{c} {self.f}>"
