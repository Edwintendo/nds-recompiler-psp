"""CPU semantics: translated code must match Unicorn (ARM946) bit for bit."""
import random
import pytest
from harness import check, DATA

D = f"{DATA:#x}"
DATA_BYTES = bytes(range(256)) * 4


# ---------------- ARM data processing: randomised ----------------
DP = ["and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "orr", "bic"]
CMP = ["tst", "teq", "cmp", "cmn"]
SHIFTS = ["lsl", "lsr", "asr", "ror"]
EDGE = [0, 1, 2, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFE, 0x80000001, 31, 32, 33, 0x100]


def _val(rng):
    return rng.choice(EDGE) if rng.random() < 0.5 else rng.getrandbits(32)


def _op2(rng):
    k = rng.randrange(4)
    if k == 0:
        return f"#{rng.choice([0, 1, 0xFF, 0xFF000000, 0x3FC, 0xF000000F])}"
    if k == 1:
        return f"r{rng.randrange(8)}"
    if k == 2:
        sh = rng.choice(SHIFTS)
        amt = rng.randrange(1, 32)
        return f"r{rng.randrange(8)}, {sh} #{amt}"
    if k == 3:
        sh = rng.choice(SHIFTS + ["rrx"])
        if sh == "rrx":
            return f"r{rng.randrange(8)}, rrx"
        return f"r{rng.randrange(8)}, {sh} r{rng.randrange(8, 10)}"


@pytest.mark.parametrize("seed", range(12))
def test_arm_dp_random(seed):
    rng = random.Random(seed)
    lines = []
    for _ in range(40):
        if rng.random() < 0.2:
            lines.append(f"{rng.choice(CMP)} r{rng.randrange(8)}, {_op2(rng)}")
        else:
            op = rng.choice(DP + ["mov", "mvn"])
            s = "s" if rng.random() < 0.6 else ""
            cond = rng.choice(["", "", "", "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"])
            if op in ("mov", "mvn"):
                lines.append(f"{op}{s}{cond} r{rng.randrange(8)}, {_op2(rng)}")
            else:
                lines.append(f"{op}{s}{cond} r{rng.randrange(8)}, r{rng.randrange(8)}, {_op2(rng)}")
    lines.append("bx lr")
    regs = [_val(rng) for _ in range(8)] + [rng.choice([0, 1, 4, 31, 32, 33, 255, 256, 0x1E0]) for _ in range(2)]
    check("\n".join(lines), regs=regs, flags=rng.randrange(16))


def test_arm_carry_shift_edge():
    check("""
        movs r0, r1, lsr #32
        movs r2, r1, asr #32
        movs r3, r1, lsl #1
        movs r4, r1, rrx
        movs r5, r1, ror r6
        movs r7, r1, lsl r8
        bx lr""", regs=[0, 0x80000001, 0, 0, 0, 0, 32, 0, 33], flags=0b0010)


# ---------------- multiply / DSP / CLZ ----------------
@pytest.mark.parametrize("seed", range(4))
def test_arm_multiply(seed):
    rng = random.Random(100 + seed)
    check("""
        mul r8, r0, r1
        mla r9, r2, r3, r4
        muls r10, r5, r6
        umull r11, r12, r0, r1
        smull r0, r1, r2, r3
        umlal r2, r3, r4, r5
        smlals r4, r5, r6, r7
        bx lr""", regs=[_val(rng) for _ in range(8)])


@pytest.mark.parametrize("seed", range(4))
def test_arm_dsp(seed):
    rng = random.Random(200 + seed)
    check("""
        smulbb r8, r0, r1
        smultb r9, r0, r1
        smulbt r10, r2, r3
        smultt r11, r2, r3
        smlabb r12, r4, r5, r6
        smulwb r0, r4, r5
        smlawt r1, r6, r7, r2
        smlalbt r2, r3, r6, r7
        qadd r4, r4, r5
        qsub r5, r6, r7
        qdadd r6, r6, r7
        clz r7, r7
        bx lr""", regs=[_val(rng) for _ in range(8)])


# ---------------- loads / stores ----------------
def test_arm_ldr_str_forms():
    check(f"""
        ldr r0, ={D}
        ldr r1, [r0]
        ldr r2, [r0, #4]!
        ldr r3, [r0], #8
        ldrb r4, [r0, #3]
        ldrh r5, [r0, #6]
        ldrsb r6, [r0, #0x83]
        ldrsh r7, [r0, #0x82]
        mov r11, #3
        ldr r8, [r0, r11, lsl #2]
        ldr r9, [r0, #-4]
        str r1, [r0, #0x40]
        strb r2, [r0, #0x45]
        strh r3, [r0, #0x48]
        str r4, [r0, #0x50]!
        str r5, [r0], #-0x10
        bx lr""", regs=[0, 1], data=DATA_BYTES)


def test_arm_ldrd_strd_swp():
    check(f"""
        ldr r0, ={D}
        ldrd r2, r3, [r0, #8]
        strd r2, r3, [r0, #0x20]
        add r1, r0, #0x30
        swp r4, r2, [r1]
        swpb r5, r3, [r0]
        bx lr""", data=DATA_BYTES)


def test_arm_ldm_stm():
    check(f"""
        push {{r4-r11, lr}}
        ldr r0, ={D}
        ldmia r0!, {{r1-r3}}
        ldmib r0, {{r4, r5}}
        ldmda r0, {{r6, r7}}
        ldmdb r0!, {{r8, r9}}
        add r10, r0, #0x100
        stmia r10!, {{r1-r4}}
        stmdb r10, {{r5-r7}}
        stmib r10!, {{r8, r9}}
        stmda r10, {{r1, r2}}
        pop {{r4-r11, lr}}
        bx lr""", data=DATA_BYTES)


def test_block_transfer_across_page():
    # 16 KB page boundary at 0x02380000: push/pop and LDM/STM straddling it use the bounce path
    regs = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0x02380008]
    check("""
        push {r0-r7}
        pop {r8-r11}
        sub r0, sp, #4
        stmia r0, {r1-r6}
        ldmda sp!, {r1, r2}
        add sp, sp, #24
        bx lr""", regs=regs)


# ---------------- control flow ----------------
def test_arm_loop_and_call():
    check("""
        push {r4, lr}
        mov r4, #10
        movs r0, #0
    loop:
        bl addone
        subs r4, r4, #1
        bne loop
        pop {r4, pc}
    addone:
        add r0, r0, #3
        bx lr""")


def test_arm_conditional_return_and_tail_call():
    check("""
        cmp r0, #5
        bxeq lr
        add r0, r0, #1
        b other
    other:
        mov r1, #7
        movs pc, lr
    """.replace("movs pc, lr", "mov pc, lr"), regs=[3])


def test_arm_jump_table():
    for v in (0, 2, 3, 9):
        check("""
            cmp r0, #3
            addls pc, pc, r0, lsl #2
            b default
            b c0
            b c1
            b c2
            b c3
        c0: mov r1, #10
            bx lr
        c1: mov r1, #11
            bx lr
        c2: mov r1, #12
            bx lr
        c3: mov r1, #13
            bx lr
        default:
            mov r1, #99
            bx lr""", regs=[v])


def test_arm_indirect_call_via_mov_lr_pc():
    check("""
        push {lr}
        ldr r3, =target
        mov r0, #1
        mov lr, pc
        bx r3
        add r0, r0, #100
        pop {pc}
    target:
        push {r4, lr}
        add r0, r0, #20
        pop {r4, pc}
        .word 0
    """)


def test_arm_to_thumb_interworking():
    # ARM caller -> Thumb callee through BLX imm and BX register, Thumb returns with POP {pc}
    check("""
        push {r4, lr}
        mov r0, #1
        blx tfunc
        ldr r3, =tfunc2+1
        blx r3
        pop {r4, pc}
        .thumb
    tfunc:
        push {lr}
        adds r0, #5
        pop {pc}
        .align 2
    tfunc2:
        lsls r0, r0, #2
        bx lr
        .arm
        .align 2
    """.replace(".thumb", ".code 16").replace(".arm", ".code 32"))


# ---------------- Thumb ----------------
T_ALU = ["ands", "eors", "lsls", "lsrs", "asrs", "adcs", "sbcs", "rors", "tst", "negs", "cmp", "cmn", "orrs", "muls", "bics", "mvns"]


@pytest.mark.parametrize("seed", range(10))
def test_thumb_alu_random(seed):
    rng = random.Random(300 + seed)
    lines = []
    for _ in range(40):
        k = rng.randrange(5)
        a, b = rng.randrange(8), rng.randrange(8)
        if k == 0:
            op = rng.choice(T_ALU)
            lines.append(f"muls r{a}, r{b}, r{a}" if op == "muls" else f"{op} r{a}, r{b}")
        elif k == 1:
            lines.append(f"{rng.choice(['lsls', 'lsrs', 'asrs'])} r{a}, r{b}, #{rng.randrange(1, 32)}")
        elif k == 2:
            lines.append(f"{rng.choice(['adds', 'subs'])} r{a}, r{b}, r{rng.randrange(8)}")
        elif k == 3:
            lines.append(f"{rng.choice(['adds', 'subs', 'movs', 'cmp'])} r{a}, #{rng.randrange(256)}")
        else:
            lines.append(f"{rng.choice(['adds', 'subs'])} r{a}, r{b}, #{rng.randrange(8)}")
    lines.append("bx lr")
    check("\n".join(lines), thumb=True, regs=[_val(rng) for _ in range(8)], flags=rng.randrange(16))


def test_thumb_memory_and_stack():
    check(f"""
        push {{r4-r7, lr}}
        ldr r0, ={D}
        ldr r1, [r0, #4]
        ldrb r2, [r0, #5]
        ldrh r3, [r0, #6]
        movs r4, #0x81
        ldrsb r5, [r0, r4]
        ldrsh r6, [r0, r4]
        str r1, [r0, #0x40]
        strb r2, [r0, r4]
        strh r3, [r0, #0x3e]
        sub sp, #16
        str r1, [sp, #4]
        ldr r7, [sp, #4]
        add r4, sp, #8
        add sp, #16
        ldmia r0!, {{r1, r2}}
        adds r0, #0x60
        stmia r0!, {{r1-r3}}
        mov r8, r1
        add r8, r2
        cmp r8, r3
        mov r1, r8
        pop {{r4-r7, pc}}
    """, thumb=True, data=DATA_BYTES)


def test_thumb_branches_and_calls():
    check("""
        push {r4, lr}
        movs r4, #0
        movs r0, #0
    loop:
        bl inc
        adds r4, #1
        cmp r4, #6
        blt loop
        beq never
        pop {r4, pc}
    never:
        movs r0, #255
        pop {r4, pc}
    inc:
        adds r0, #7
        bx lr
    """, thumb=True)


def test_thumb_to_arm_blx():
    check("""
        push {lr}
        movs r0, #3
        blx afunc
        pop {pc}
        .align 2
        .code 32
    afunc:
        add r0, r0, r0, lsl #4
        bx lr
    """, thumb=True)
