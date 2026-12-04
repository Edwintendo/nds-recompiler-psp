"""C back-end: one C function per guest function.

Registers r0-r14 and NZCV live in C locals (loaded at entry only when live) and
are written back to the context only around calls, returns and HLE entries. Reads of
r15 become constants. Direct BL/BLX become direct C calls, so the C compiler sees the
whole call graph; indirect transfers go through rt_call (binary search in the
generated dispatch table).

Return handling: a return (BX LR, POP {..,PC}, LDR PC,[SP],#4, MOV PC,LR) is a C
return. If the address being returned to differs from the LR the function was entered
with, rt_bad_return is called first so the mismatch is visible instead of silently
wrong.
"""
from .arm import decode_at
from .arm.insn import COND_AL, PC, LR, SP, DP_LOGICAL, DP_NO_RESULT
from .analysis.flow import classify, is_return, is_call_pattern, is_pc_relative_jump
from .analysis import liveness as LV

COND_C = {0: "z", 1: "!z", 2: "c", 3: "!c", 4: "n", 5: "!n", 6: "v", 7: "!v",
          8: "(c && !z)", 9: "(!c || z)", 10: "(n == v)", 11: "(n != v)",
          12: "(!z && n == v)", 13: "(z || n != v)"}


def hx(v):
    return f"0x{v & 0xFFFFFFFF:08x}u"


class Emitter:
    def __init__(self, image, funcs, fold_literals=True, abi_calls=True, hooks=None, extern=None):
        """extern: an Emitter for another namespace (the static module) whose functions
        this one may call directly."""
        from .hooks import Hooks
        self.hooks = hooks or Hooks()
        self.image = image
        self.fold = fold_literals
        self.extern = extern
        self.by_key = dict(extern.by_key) if extern else {}
        self.by_key.update({f.key: f for f in funcs})
        self.abi = {}
        self.live_out = {}
        self.live_in = {}
        self.cur = None   # live-out set of the instruction being emitted (None: everything live)
        self._solve_abi(funcs, abi_calls)
        for k in self.hooks.funcs:
            self.abi[k] = False
        for k in list(self.ret_flags):
            if self.extern and k in self.extern.by_key and k not in self.extern.ret_flags:
                pass   # an overlay reading a static function's flags: rare, not propagated

    def _solve_abi(self, funcs, enabled=True):
        """Fixpoint: start with every function ABI-conforming and drop the ones whose entry
        reads callee-saved registers or flags, until nothing changes."""
        self.abi = dict(self.extern.abi) if self.extern else {}
        self.abi.update({f.key: enabled for f in funcs})
        # the entry point's flags are observable (its caller is outside the translation)
        self.ret_flags = {(self.image.entry, self.image.entry_thumb)}
        abi_of = (lambda a, th: self.abi.get((a, th))) if enabled else (lambda a, th: None)
        rf = lambda key: key in self.ret_flags
        for _ in range(50):
            changed = False
            for f in funcs:
                li, lo = LV.analyze(f, self.image, decode_at, abi_of, lambda i, f=f: self.falls_through(i, f), rf)
                self.live_out[f.key] = lo
                self.live_in[f.key] = li
                ok = enabled and not LV.entry_uses(f, li)
                if ok != self.abi[f.key]:
                    self.abi[f.key] = ok
                    changed = True
                # callees whose returned flags are read after the call
                for a, ins in f.insns.items():
                    if ins.kind == "b" and ins["link"] and lo[a] & LV.FLAGS:
                        th = (not ins.thumb) if ins["exchange"] else ins.thumb
                        k = (ins["target"], th)
                        if k not in self.ret_flags:
                            self.ret_flags.add(k)
                            changed = True
            if not changed:
                break

    def live(self, loc):
        return self.cur is None or loc in self.cur

    @staticmethod
    def wb_set(locs):
        st = [f"ctx->r[{r}] = r{r};" for r in sorted(l for l in locs if l < 15)]
        st += [f"ctx->{n} = {n};" for l, n in ((16, "n"), (17, "z"), (18, "c"), (19, "v")) if l in locs]
        return " ".join(st)

    @staticmethod
    def rl_set(locs):
        st = [f"r{r} = ctx->r[{r}];" for r in sorted(l for l in locs if l < 15)]
        st += [f"{n} = ctx->{n};" for l, n in ((16, "n"), (17, "z"), (18, "c"), (19, "v")) if l in locs]
        return " ".join(st)

    # ---------- helpers ----------
    def reg(self, r, ins, regshift=False):
        if r == PC:
            return hx(ins.pc_read + (4 if regshift and not ins.thumb else 0))
        return f"r{r}"

    def fn_ref(self, addr, thumb):
        return self.by_key.get((addr, thumb))

    def shift_imm(self, rmv, sh, amt):
        """value, carry for the ARM immediate-shift forms"""
        if sh == 0:
            if amt == 0:
                return rmv, None
            return f"({rmv} << {amt})", f"(({rmv} >> {32 - amt}) & 1u)"
        if sh == 1:
            if amt == 0:
                return "0u", f"({rmv} >> 31)"
            return f"({rmv} >> {amt})", f"(({rmv} >> {amt - 1}) & 1u)"
        if sh == 2:
            if amt == 0:
                return f"(uint32_t)((int32_t){rmv} >> 31)", f"({rmv} >> 31)"
            return f"(uint32_t)((int32_t){rmv} >> {amt})", f"((uint32_t)((int32_t){rmv} >> {amt - 1}) & 1u)"
        if amt == 0:  # RRX
            return f"((c << 31) | ({rmv} >> 1))", f"({rmv} & 1u)"
        return f"(({rmv} >> {amt}) | ({rmv} << {32 - amt}))", f"(({rmv} >> {amt - 1}) & 1u)"

    def op2(self, ins, o, need_carry, pre):
        """Returns (expr, carry_expr|None); may append setup statements to pre."""
        if o[0] == "imm":
            return hx(o[1]), (str(o[2]) + "u" if o[2] is not None else None)
        if o[0] == "regimm":
            return self.shift_imm(self.reg(o[1], ins), o[2], o[3])
        rm, sh, rs = o[1], o[2], o[3]
        fn = ["lsl", "lsr", "asr", "ror"][sh]
        rmv, rsv = self.reg(rm, ins, True), self.reg(rs, ins, True)
        if need_carry:
            pre.append(f"uint32_t sc = c; uint32_t sv = rt_{fn}_c({rmv}, {rsv}, &sc);")
            return "sv", "sc"
        return f"rt_{fn}({rmv}, {rsv})", None

    # ---------- control transfer snippets ----------
    def ret_seq(self, ins, texpr):
        return (f"{{ uint32_t t = {texpr}; @WB_RET@ "
                f"if ((t & ~1u) != (entry_lr & ~1u)) rt_bad_return(ctx, {hx(ins.addr)}, t, entry_lr); return; }}")

    def jump_seq(self, ins, texpr, fn):
        """Computed jump that is not a return. Recovered switch tables become a C switch on
        the computed target; anything unexpected still goes through rt_call."""
        kind, data = classify(ins, self.image, decode_at)
        if kind == "table":
            cases = " ".join(f"case {hx(t)}: goto L_{t:08x};" for t in sorted(set(data[1])) if t in fn.insns)
            return (f"{{ uint32_t t = {texpr}; switch (t & ~1u) {{ {cases} }} "
                    f"{self.jump_seq_plain(ins, 't', fn)} }}")
        return self.jump_seq_plain(ins, texpr, fn)

    def jump_seq_plain(self, ins, texpr, fn):
        if is_pc_relative_jump(ins):
            cases = " ".join(f"case {hx(a)}: goto L_{a:08x};" for a in sorted(fn.insns) if a > ins.addr)
            return (f"{{ uint32_t tr = {texpr}; switch (tr & ~1u) {{ {cases} }} "
                    + self._jump_seq_plain(ins, "tr", fn) + " }")
        return self._jump_seq_plain(ins, texpr, fn)

    def _jump_seq_plain(self, ins, texpr, fn):
        if self.is_call_pattern(ins, fn):
            return f"{{ uint32_t tj = {texpr}; NDS_WB(); rt_call(ctx, tj); NDS_RL(); }}"
        # A computed jump is a tail call: the callee returns to whatever LR holds. When LR
        # was pointed elsewhere first (`ldr lr, =X; bx r0`), execution continues at X.
        return (f"{{ uint32_t tj = {texpr}, cont = r14; NDS_WB(); "
                f"if ((tj & ~1u) == (entry_lr & ~1u)) return; rt_call(ctx, tj); "
                f"if ((cont & ~1u) != (entry_lr & ~1u)) rt_call(ctx, cont); return; }}")

    def is_call_pattern(self, ins, fn):
        return ins.addr - 4 in fn.insns and is_call_pattern(ins, self.image, decode_at)

    def tail_or_call(self, addr, thumb, tail):
        f = self.fn_ref(addr, thumb)
        g = addr | (1 if thumb else 0)
        if f:
            call = f"{f.cname}(ctx);"
        else:
            call = f"rt_call(ctx, {hx(g)});"
        if tail:
            return f"NDS_WB(); {call} return;"
        if f and self.abi.get(f.key) and self.cur is not None:
            reload = self.cur & (LV.ABI_CLOBBER - {LR})
            return f"{self.wb_set(LV.ABI_ARGS | {LR})} {call} {self.rl_set(reload)}".strip()
        return f"NDS_WB(); {call} NDS_RL();"

    # ---------- instruction bodies ----------
    def body(self, ins, fn):
        at = self.hooks.ats.get(ins.addr)
        if at and at[0] == ins.thumb:
            _, cfn, then = at
            st = f"NDS_WB(); {cfn}(ctx); NDS_RL();"
            if then == "return":
                st += " " + self.ret_seq(ins, "r14")
            elif then == "pop_return":
                st += " { uint32_t pv = rt_r32(r13); r13 += 4u; " + self.ret_seq(ins, "pv") + " }"
            return st
        k = ins.kind
        m = getattr(self, "e_" + k)
        return m(ins, fn)

    def e_nop(self, ins, fn):
        return ""

    def e_undef(self, ins, fn):
        return f'NDS_WB(); rt_fatal(ctx, {hx(ins.addr)}, {hx(ins.raw)}, "undefined instruction");'

    def e_dp(self, ins, fn):
        op, s, rd, rn = ins["op"], ins["s"], ins["rd"], ins["rn"]
        logical = op in DP_LOGICAL
        pre = []
        b, carry = self.op2(ins, ins["op2"], s and logical, pre)
        a = self.reg(rn, ins, ins["op2"][0] == "regreg")
        st = list(pre)
        st.append(f"uint32_t a = {a}, b = {b}, res;" if op not in ("mov", "mvn") else f"uint32_t b = {b}, res;")
        flags = []
        if op in ("and", "tst"):
            st.append("res = a & b;")
        elif op in ("eor", "teq"):
            st.append("res = a ^ b;")
        elif op == "orr":
            st.append("res = a | b;")
        elif op == "bic":
            st.append("res = a & ~b;")
        elif op == "mov":
            st.append("res = b;")
        elif op == "mvn":
            st.append("res = ~b;")
        elif op in ("add", "cmn"):
            st.append("res = a + b;")
            flags = ["c = res < a;", "v = ((a ^ res) & (b ^ res)) >> 31;"]
        elif op in ("sub", "cmp"):
            st.append("res = a - b;")
            flags = ["c = a >= b;", "v = ((a ^ b) & (a ^ res)) >> 31;"]
        elif op == "rsb":
            st.append("res = b - a;")
            flags = ["c = b >= a;", "v = ((b ^ a) & (b ^ res)) >> 31;"]
        elif op == "adc":
            st.append("uint64_t t64 = (uint64_t)a + b + c; res = (uint32_t)t64;")
            flags = ["c = (uint32_t)(t64 >> 32);", "v = ((a ^ res) & (b ^ res)) >> 31;"]
        elif op == "sbc":
            st.append("uint32_t bc = 1u - c; res = a - b - bc;")
            flags = ["c = (uint64_t)a >= (uint64_t)b + bc;", "v = ((a ^ b) & (a ^ res)) >> 31;"]
        elif op == "rsc":
            st.append("uint32_t bc = 1u - c; res = b - a - bc;")
            flags = ["c = (uint64_t)b >= (uint64_t)a + bc;", "v = ((b ^ a) & (b ^ res)) >> 31;"]
        if s and rd != PC or op in DP_NO_RESULT:
            if logical:
                if carry is not None and self.live(LV.C):
                    st.append(f"c = {carry};")
            else:
                st.extend(fl for fl in flags if self.live(LV.C if fl.startswith("c") else LV.V))
            if self.live(LV.N):
                st.append("n = res >> 31;")
            if self.live(LV.Z):
                st.append("z = res == 0;")
        if op in DP_NO_RESULT:
            return "{ " + " ".join(st) + " }"
        if rd == PC:
            if s:
                return f'NDS_WB(); rt_fatal(ctx, {hx(ins.addr)}, {hx(ins.raw)}, "data-processing to PC with S (exception return)");'
            if is_return(ins):
                return self.ret_seq(ins, "r14")
            st.append("res = " + ("res | 1u;" if ins.thumb else "res & ~3u;"))
            return "{ " + " ".join(st) + " " + self.jump_seq(ins, "res", fn) + " }"
        st.append(f"r{rd} = res;")
        return "{ " + " ".join(st) + " }"

    def e_mul(self, ins, fn):
        op, s = ins["op"], ins["s"]
        rm, rs = self.reg(ins["rm"], ins), self.reg(ins["rs"], ins)
        if op in ("mul", "mla"):
            e = f"{rm} * {rs}" + (f" + {self.reg(ins['ra'], ins)}" if op == "mla" else "")
            st = f"uint32_t res = {e}; r{ins['rd']} = res;"
            if s:
                st += (" n = res >> 31;" if self.live(LV.N) else "") + (" z = res == 0;" if self.live(LV.Z) else "")
            return "{ " + st + " }"
        lo, hi = ins["rdlo"], ins["rdhi"]
        if op[0] == "s":
            st = f"uint64_t p = (uint64_t)((int64_t)(int32_t){rm} * (int64_t)(int32_t){rs});"
        else:
            st = f"uint64_t p = (uint64_t){rm} * (uint64_t){rs};"
        if op.endswith("mlal"):
            st += f" p += ((uint64_t)r{hi} << 32) | r{lo};"
        st += f" r{lo} = (uint32_t)p; r{hi} = (uint32_t)(p >> 32);"
        if s:
            st += (" n = (uint32_t)(p >> 63);" if self.live(LV.N) else "") + (" z = p == 0;" if self.live(LV.Z) else "")
        return "{ " + st + " }"

    def e_dsp(self, ins, fn):
        op = ins["op"]
        R = lambda k: self.reg(ins[k], ins)
        half = lambda r, sel: f"(int32_t)(int16_t)({R(r)} >> {16 if sel else 0})"
        if op == "smulxy":
            return f"r{ins['rd']} = (uint32_t)({half('rm', ins['x'])} * {half('rs', ins['y'])});"
        if op == "smlaxy":
            return (f"{{ int64_t s64 = (int64_t)({half('rm', ins['x'])} * {half('rs', ins['y'])}) + (int32_t){R('ra')}; "
                    f"if (s64 != (int32_t)s64) ctx->q = 1; r{ins['rd']} = (uint32_t)s64; }}")
        if op == "smulwy":
            return f"r{ins['rd']} = (uint32_t)(((int64_t)(int32_t){R('rm')} * {half('rs', ins['y'])}) >> 16);"
        if op == "smlawy":
            return (f"{{ int64_t s64 = (((int64_t)(int32_t){R('rm')} * {half('rs', ins['y'])}) >> 16) + (int32_t){R('ra')}; "
                    f"if (s64 != (int32_t)s64) ctx->q = 1; r{ins['rd']} = (uint32_t)s64; }}")
        if op == "smlalxy":
            lo, hi = ins["rdlo"], ins["rdhi"]
            return (f"{{ int64_t s64 = (int64_t)(((uint64_t)r{hi} << 32) | r{lo}) + "
                    f"(int64_t)({half('rm', ins['x'])} * {half('rs', ins['y'])}); "
                    f"r{lo} = (uint32_t)s64; r{hi} = (uint32_t)((uint64_t)s64 >> 32); }}")
        rm, rn = f"(int64_t)(int32_t){R('rm')}", f"(int64_t)(int32_t){R('rn')}"
        if op in ("qdadd", "qdsub"):
            rn = f"(int64_t)rt_sat(2 * {rn}, &ctx->q)"
        sign = "+" if op in ("qadd", "qdadd") else "-"
        return f"r{ins['rd']} = (uint32_t)rt_sat({rm} {sign} {rn}, &ctx->q);"

    def e_clz(self, ins, fn):
        return f"r{ins['rd']} = rt_clz({self.reg(ins['rm'], ins)});"

    def e_mem(self, ins, fn):
        load, size, signed = ins["load"], ins["size"], ins["signed"]
        rn, rd = ins["rn"], ins["rd"]
        # constant literal-pool load
        if "abs" in ins.f and load and size == 4 and rd != PC and self.fold:
            a = ins["abs"]
            if a % 4 == 0 and self.image.is_code(a) and self.image.r32(a) is not None:
                return f"r{rd} = {hx(self.image.r32(a))};  /* literal @{a:08x} */"
        st = []
        if "abs" in ins.f:
            st.append(f"uint32_t ea = {hx(ins['abs'])};")
            wb = False
        else:
            base = self.reg(rn, ins)
            off = ins["off"]
            if off[0] == "imm":
                offe = hx(off[1])
            else:
                offe = self.shift_imm(self.reg(off[1], ins), off[2], off[3])[0]
            sign = "+" if ins["up"] else "-"
            st.append(f"uint32_t base = {base}, nb = base {sign} {offe};")
            st.append("uint32_t ea = " + ("nb;" if ins["pre"] else "base;"))
            wb = ins["wb"] and rn != PC
        if load:
            if size == 8:
                st.append("uint32_t lv = rt_r32(ea), lv2 = rt_r32(ea + 4);")
            else:
                rd_fn = {4: "rt_ldr32(ea)", 2: "rt_r16(ea)", 1: "rt_r8(ea)"}[size]
                if signed:
                    rd_fn = f"(uint32_t)(int32_t)({'int16_t' if size == 2 else 'int8_t'}){rd_fn}"
                st.append(f"uint32_t lv = {rd_fn};")
            if wb:
                st.append(f"r{rn} = nb;")
            if rd == PC:
                if is_return(ins):
                    return "{ " + " ".join(st) + " " + self.ret_seq(ins, "lv") + " }"
                return "{ " + " ".join(st) + " " + self.jump_seq(ins, "lv", fn) + " }"
            st.append(f"r{rd} = lv;")
            if size == 8:
                st.append(f"r{rd + 1} = lv2;")
        else:
            val = hx(ins.addr + 12) if rd == PC else f"r{rd}"
            if size == 8:
                st.append(f"rt_w32(ea, r{rd}); rt_w32(ea + 4, {self.reg(rd + 1, ins)});")
            else:
                st.append(f"rt_w{size * 8}(ea, {val});")
            if wb:
                st.append(f"r{rn} = nb;")
        return "{ " + " ".join(st) + " }"

    def e_block(self, ins, fn):
        if ins["sbit"]:
            return f'NDS_WB(); rt_fatal(ctx, {hx(ins.addr)}, {hx(ins.raw)}, "LDM/STM with S bit");'
        regs, rn, mode = ins["regs"], ins["rn"], ins["mode"]
        cnt = len(regs)
        if cnt == 0:
            return ""
        if rn == 15:   # unpredictable on ARMv5; only seen when data is decoded as code
            return f'NDS_WB(); rt_fatal(ctx, {hx(ins.addr)}, {hx(ins.raw)}, "LDM/STM based on PC");'
        start = {"ia": "base", "ib": "base + 4u", "da": f"base - {4 * cnt - 4}u", "db": f"base - {4 * cnt}u"}[mode]
        nb = f"base + {4 * cnt}u" if mode[0] == "i" else f"base - {4 * cnt}u"
        st = [f"uint32_t base = r{rn}, a = {start};"]
        if ins["load"]:
            st.append(f"const uint32_t *bp = rt_blkr(a, {4 * cnt}u);")
            for i, r in enumerate(regs):
                st.append(f"uint32_t l{r} = bp[{i}];")
            if ins["wb"] and rn not in regs:
                st.append(f"r{rn} = {nb};")
            for r in regs:
                if r != PC:
                    st.append(f"r{r} = l{r};")
            if PC in regs:
                if is_return(ins):
                    return "{ " + " ".join(st) + " " + self.ret_seq(ins, "l15") + " }"
                return "{ " + " ".join(st) + " " + self.jump_seq(ins, "l15", fn) + " }"
        else:
            st.append(f"uint32_t *bp = rt_blkw(a, {4 * cnt}u);")
            for i, r in enumerate(regs):
                val = hx(ins.addr + 12) if r == PC else f"r{r}"
                st.append(f"bp[{i}] = {val};")
            st.append(f"rt_blkw_end(bp, a, {4 * cnt}u);")
            if ins["wb"]:
                st.append(f"r{rn} = {nb};")
        return "{ " + " ".join(st) + " }"

    def e_swp(self, ins, fn):
        rn, rm, rd = self.reg(ins["rn"], ins), self.reg(ins["rm"], ins), ins["rd"]
        if ins["byte"]:
            return f"{{ uint32_t a = {rn}, t = rt_r8(a); rt_w8(a, {rm}); r{rd} = t; }}"
        return f"{{ uint32_t a = {rn}, t = rt_ldr32(a); rt_w32(a, {rm}); r{rd} = t; }}"

    def e_b(self, ins, fn):
        t = ins["target"]
        if ins["link"]:
            th = (not ins.thumb) if ins["exchange"] else ins.thumb
            ret = ins.next | (1 if ins.thumb else 0)
            return f"r14 = {hx(ret)}; " + self.tail_or_call(t, th, tail=False)
        if t in fn.insns and (t != fn.addr or t in fn.labels):
            if t <= ins.addr:   # loop back-edge: an interrupt could be taken here
                return f"NDS_IRQ_CHECK(); goto L_{t:08x};"
            return f"goto L_{t:08x};"
        return self.tail_or_call(t, ins.thumb, tail=True)

    def e_bx(self, ins, fn):
        rm = self.reg(ins["rm"], ins)
        if ins["link"]:
            ret = ins.next | (1 if ins.thumb else 0)
            return f"{{ uint32_t t = {rm}; r14 = {hx(ret)}; NDS_WB(); rt_call(ctx, t); NDS_RL(); }}"
        if ins["rm"] == LR or self.popped_just_before(ins, fn):
            return self.ret_seq(ins, rm)
        return self.jump_seq(ins, rm, fn)

    def popped_just_before(self, ins, fn):
        """`pop {rX}; bx rX` is a return (Thumb code returning to ARM callers does this):
        rX holds the LR the prologue pushed, even when we entered mid-function."""
        p = fn.insns.get(ins.addr - (2 if ins.thumb else 4))
        return (p is not None and p.kind == "block" and p.cond == ins.cond and p["load"] and p["rn"] == 13 and p["wb"]
                and ins["rm"] in p["regs"] and p["mode"] == "ia")

    def e_swi(self, ins, fn):
        return f"NDS_WB(); rt_swi(ctx, {ins['num']}u, {hx(ins.addr)}); NDS_RL();"

    def e_mrs(self, ins, fn):
        return f"NDS_WB(); r{ins['rd']} = rt_mrs(ctx, {int(ins['spsr'])});"

    def e_msr(self, ins, fn):
        src = ins["src"]
        val = hx(src[1]) if src[0] == "imm" else self.reg(src[1], ins)
        return f"{{ uint32_t mv = {val}; NDS_WB(); rt_msr(ctx, {int(ins['spsr'])}, {ins['mask']}u, mv); NDS_RL(); }}"

    def e_cp(self, ins, fn):
        a = f"{ins['cp']}u, {ins['opc1']}u, {ins['crn']}u, {ins['crm']}u, {ins['opc2']}u"
        if ins["load"]:
            if ins["rd"] == PC:
                return f"{{ uint32_t fl = rt_mrc(ctx, {a}); n = fl >> 31; z = (fl >> 30) & 1; c = (fl >> 29) & 1; v = (fl >> 28) & 1; }}"
            return f"r{ins['rd']} = rt_mrc(ctx, {a});"
        return f"rt_mcr(ctx, {a}, {self.reg(ins['rd'], ins)});"

    # ---------- whole function ----------
    def falls_through(self, ins, fn):
        if ins.cond != COND_AL:
            return True
        kind, _ = classify(ins, self.image, decode_at)
        if kind in ("goto", "table", "ret", "stop"):
            return False
        if kind == "ijump":
            return self.is_call_pattern(ins, fn) or is_pc_relative_jump(ins)
        return True

    def function(self, fn):
        hk = self.hooks.funcs.get(fn.key)
        if hk:
            return f"void {fn.cname}(NdsCtx *ctx) {{ {hk}(ctx); }}"
        addrs = sorted(fn.insns)
        labels = set(fn.labels)
        for a in addrs:
            if is_pc_relative_jump(fn.insns[a]):
                labels |= {b for b in addrs if b > a}
        tail = {}
        for i, a in enumerate(addrs):
            ins = fn.insns[a]
            if not self.falls_through(ins, fn):
                continue
            nxt = ins.next
            if i + 1 < len(addrs) and addrs[i + 1] == nxt:
                continue
            if nxt in fn.insns:
                labels.add(nxt)
                tail[a] = f"goto L_{nxt:08x};"
            elif (nxt, fn.thumb) in self.by_key:
                tail[a] = self.tail_or_call(nxt, fn.thumb, tail=True)
            else:
                tail[a] = f'rt_fatal(ctx, {hx(nxt)}, 0, "fell through out of discovered code");'
        out = [f"void {fn.cname}(NdsCtx *ctx) {{"]
        lo = self.live_out.get(fn.key)
        valid, ret = self.state_sets(fn)
        loaded = valid if valid == LV.ALL else self.load_set(fn)
        for r in range(15):
            out.append(f"    uint32_t r{r} = ctx->r[{r}];" if r in loaded else f"    uint32_t r{r} = 0;")
        for loc, nm in ((LV.N, "n"), (LV.Z, "z"), (LV.C, "c"), (LV.V, "v")):
            out.append(f"    uint32_t {nm} = ctx->{nm};" if loc in loaded else f"    uint32_t {nm} = 0;")
        out.append("    const uint32_t entry_lr = r14; (void)entry_lr;")
        for a in addrs:
            ins = fn.insns[a]
            if a in labels:
                out.append(f"L_{a:08x}:;")
            self.cur = lo[a] if lo is not None else None
            b = self.body(ins, fn)
            self.cur = None
            if b:
                if ins.cond != COND_AL:
                    b = f"if ({COND_C[ins.cond]}) {{ {b} }}"
                out.append(f"    {b}  /* {a:08x} {ins.kind} */")
            if a in tail:
                out.append(f"    {tail[a]}")
        out.append(f'    rt_fatal(ctx, {hx(fn.addr)}, 0, "end of function reached");')
        out.append("}")
        text = "\n".join(out)
        if valid != LV.ALL:
            text = text.replace("NDS_WB();", self.wb_set(valid))
        return text.replace("@WB_RET@", self.wb_set(ret) if valid != LV.ALL else "NDS_WB();")

    def written(self, fn):
        w = set()
        for ins in fn.insns.values():
            _, d, md = LV.uses_defs(ins, True)
            w |= d | md
        return w

    def load_set(self, fn):
        li = self.live_in.get(fn.key, {}).get(fn.addr, LV.ALL)
        return set(li) | {LR} | (self.written(fn) & (LV.CALLEE_SAVED | {SP}))

    def state_sets(self, fn):
        """(valid, ret): locations whose C local holds the guest value (loaded or written),
        and those written back at a return. Non-ABI functions use everything."""
        if not self.abi.get(fn.key):
            return LV.ALL, LV.ALL
        valid = self.load_set(fn) | self.written(fn)
        ret = valid & (LV.REGS | (LV.FLAGS if fn.key in self.ret_flags else set()))
        return valid, ret


def emit(image, funcs, outdir, unit_size=150, fold_literals=True, abi_calls=True, hooks=None, log=print,
         ns="", extern=None, signature=None):
    """Writes the C units and the dispatch table of one namespace ('' = static module,
    'oNNN_' = overlay NNN). Returns the Emitter (for prototypes and as `extern` of overlays).
    signature: (base, size, hash) of an overlay, so the runtime can tell it is loaded."""
    import os
    os.makedirs(outdir, exist_ok=True)
    em = Emitter(image, funcs, fold_literals, abi_calls, hooks, extern)
    if abi_calls:
        log(f"{ns or 'static'}: ABI-conforming functions {sum(em.abi.get(f.key, False) for f in funcs)}/{len(funcs)}")
    n_units = 0
    for u in range(0, len(funcs), unit_size):
        name = f"nds_{ns}unit_{u // unit_size:03d}.c"
        n_units += 1
        with open(os.path.join(outdir, name), "w") as fh:
            fh.write("/* generated by ndsrc: do not edit */\n#include \"nds_funcs.h\"\n\n")
            for f in funcs[u:u + unit_size]:
                fh.write(em.function(f) + "\n\n")
    ents = sorted(funcs, key=lambda f: f.guest_ptr)
    tab = f"nds_dispatch_{ns.rstrip('_')}" if ns else "nds_dispatch"
    with open(os.path.join(outdir, f"nds_{ns}dispatch.c"), "w") as fh:
        fh.write("/* generated by ndsrc: do not edit */\n#include \"nds_funcs.h\"\n\n")
        fh.write(f"const NdsFnEntry {tab}[] = {{\n")
        for f in ents:
            fh.write(f"    {{ 0x{f.guest_ptr:08x}u, {f.cname} }},\n")
        fh.write("    { 0, 0 }\n};\n")
        fh.write(f"const unsigned {tab}_n = {len(ents)}u;\n")
    em.funcs = funcs
    em.ns = ns
    em.table = tab
    em.signature = signature
    log(f"{ns or 'static'}: emitted {len(funcs)} functions in {n_units} units")
    return em


def emit_header(outdir, emitters, hooks):
    """nds_funcs.h with every prototype, and nds_overlays.c with the overlay list."""
    import os
    with open(os.path.join(outdir, "nds_funcs.h"), "w") as fh:
        fh.write("/* generated by ndsrc: do not edit */\n#pragma once\n#include \"nds_rt.h\"\n")
        for em in emitters:
            for f in em.funcs:
                fh.write(f"void {f.cname}(NdsCtx *ctx);\n")
        for c in hooks.c_names:
            fh.write(f"void {c}(NdsCtx *ctx);\n")
    ovs = [em for em in emitters if em.ns]
    with open(os.path.join(outdir, "nds_overlays.c"), "w") as fh:
        fh.write("/* generated by ndsrc: do not edit */\n#include \"nds_funcs.h\"\n\n")
        # NDS_DYN_OVERLAYS (PSP): overlay code lives in separate objects loaded on demand,
        # so the list only names them; the runtime fills in the tables when it loads one.
        fh.write("#ifndef NDS_DYN_OVERLAYS\n")
        for em in ovs:
            fh.write(f"extern const NdsFnEntry {em.table}[];\nextern const unsigned {em.table}_n;\n")
        fh.write("#define OVT(t) t, &t##_n\n#else\n#define OVT(t) 0, 0\n#endif\n")
        fh.write("const NdsOverlay nds_overlays[] = {\n")
        for em in ovs:
            base, size, h = em.signature
            num = int(em.ns.strip("o_"))
            fh.write(f"    {{ 0x{base:08x}u, 0x{size:x}u, 0x{h:08x}u, OVT({em.table}), {num}u }},\n")
        fh.write("    { 0, 0, 0, 0, 0, 0 }\n};\n")
        fh.write(f"const unsigned nds_overlays_n = {len(ovs)}u;\n")
