"""Bit-exact test harness: the same code runs in Unicorn (ARM946) and as translated C.

Each case assembles a snippet with Keystone, runs it in Unicorn until it returns to a
magic LR, then translates it, builds it with the host gcc and compares r0-r13, NZCV
and a memory window.
"""
import os
import subprocess
import tempfile

from keystone import Ks, KS_ARCH_ARM, KS_MODE_ARM, KS_MODE_THUMB
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_MODE_THUMB
from unicorn import arm_const as A

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASE = 0x02000000
DATA = 0x02100000
STACK = 0x02380000
MAGIC_LR = 0x02FFFFF0
DUMP_LEN = 0x400

RUNTIME_SRC = ["runtime/nds_rt.c", "runtime/nds_mem.c", "hle/core/io.c", "hle/core/irq.c",
               "hle/core/bios.c", "hle/core/rom.c", "hle/core/cart.c", "hle/core/card.c", "hle/core/dma.c", "hle/core/pxi.c", "hle/core/vram.c", "hle/core/gpu2d.c", "hle/core/gx.c", "hle/core/gpu3d.c", "hle/core/timer.c", "hle/core/snd.c", "hle/core/presses.c",
               "hle/host/plat_host.c", "tests/harness/test_main.c"]

_REGS = [getattr(A, f"UC_ARM_REG_R{i}") for i in range(13)] + [A.UC_ARM_REG_SP, A.UC_ARM_REG_LR, A.UC_ARM_REG_PC]


def assemble(src, thumb=False, base=BASE):
    ks = Ks(KS_ARCH_ARM, KS_MODE_THUMB if thumb else KS_MODE_ARM)
    enc, _ = ks.asm(src, base)
    code = bytes(enc)
    if thumb and ".code 32" not in src:
        _check_thumb1(code)
    return code


def _check_thumb1(code):
    """Keystone happily emits Thumb-2; the DS has Thumb-1 only (plus BL/BLX pairs)."""
    i = 0
    while i + 1 < len(code):
        h = code[i] | (code[i + 1] << 8)
        if (h >> 11) == 0x1E:
            h2 = code[i + 2] | (code[i + 3] << 8)
            if (h2 >> 11) not in (0x1F, 0x1D):
                raise ValueError(f"Thumb-2 instruction at +{i:x}")
            i += 4
            continue
        if (h >> 11) in (0x1D, 0x1F):
            raise ValueError(f"Thumb-2 instruction at +{i:x}")
        i += 2


def run_unicorn(code, entry, thumb, regs, data, cpsr_flags):
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB if thumb else UC_MODE_ARM)
    uc.ctl_set_cpu_model(A.UC_CPU_ARM_946)
    uc.mem_map(BASE, 0x400000)
    uc.mem_map(MAGIC_LR & ~0xFFF, 0x1000)
    uc.mem_write(BASE, code)
    if data:
        uc.mem_write(DATA, data)
    for i, v in enumerate(regs):
        uc.reg_write(_REGS[i], v)
    uc.reg_write(A.UC_ARM_REG_SP, regs[13] if len(regs) > 13 else STACK)
    uc.reg_write(A.UC_ARM_REG_LR, MAGIC_LR)
    cpsr = uc.reg_read(A.UC_ARM_REG_CPSR)
    uc.reg_write(A.UC_ARM_REG_CPSR, (cpsr & 0x0FFFFFFF) | (cpsr_flags << 28))
    uc.emu_start(entry | (1 if thumb else 0), MAGIC_LR, count=200_000_000)
    out = [uc.reg_read(r) for r in _REGS[:14]]
    cpsr = uc.reg_read(A.UC_ARM_REG_CPSR)
    return out, cpsr >> 28, bytes(uc.mem_read(DATA, DUMP_LEN))


def run_translated(code, entry, thumb, regs, data, cpsr_flags, seeds=(), workdir=None):
    from ndsrc.image import Image
    from ndsrc.analysis.functions import discover
    from ndsrc.backend_c import emit, emit_header
    from ndsrc.hooks import Hooks
    img = Image.raw(code + b"\0" * 64, BASE, entry, thumb)
    funcs = discover(img, seeds=seeds, log=lambda *a: None)
    wd = workdir or tempfile.mkdtemp(prefix="ndsrc_t_")
    em = emit(img, funcs, wd, log=lambda *a: None)
    emit_header(wd, [em], Hooks())
    files = [f for f in os.listdir(wd) if f.endswith(".c")]
    blob = os.path.join(wd, "blob.bin")
    mem = bytearray(DATA - BASE + DUMP_LEN)
    mem[:len(code)] = code
    if data:
        mem[DATA - BASE:DATA - BASE + len(data)] = data
    with open(blob, "wb") as f:
        f.write(mem)
    exe = os.path.join(wd, "t")
    srcs = [os.path.join(wd, x) for x in files] + [os.path.join(ROOT, s) for s in RUNTIME_SRC]
    cmd = ["gcc", "-O1", "-w", "-std=gnu11", "-fwrapv", "-fno-strict-aliasing", f"-I{ROOT}/runtime", f"-I{ROOT}/hle/core", "-o", exe] + srcs + ["-lm"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("gcc failed:\n" + r.stderr[:4000])
    rs = list(regs) + [0] * (16 - len(regs))
    if len(regs) <= 13:
        rs[13] = STACK
    cpsr = (cpsr_flags << 28) | (0x3F if thumb else 0x1F)
    dump = os.path.join(wd, "dump.bin")
    args = [exe, blob, f"{BASE:x}", f"{entry | (1 if thumb else 0):x}", f"{cpsr:x}"] + \
           [f"{v:x}" for v in rs] + [f"{DATA:x}", f"{DUMP_LEN:x}", dump]
    r = subprocess.run(args, capture_output=True, text=True, timeout=20)
    if r.returncode:
        raise RuntimeError(f"translated run failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
    vals = dict(line.split("=") for line in r.stdout.split())
    out = [int(vals[f"r{i}"], 16) for i in range(14)]
    nzcv = int(vals["nzcv"], 2)
    with open(dump, "rb") as f:
        mem = f.read()
    return out, nzcv, mem


def check(src, thumb=False, regs=(), data=b"", flags=0, seeds=()):
    code = assemble(src, thumb)
    regs = list(regs)
    u = run_unicorn(code, BASE, thumb, regs, data, flags)
    t = run_translated(code, BASE, thumb, regs, data, flags, seeds)
    names = [f"r{i}" for i in range(13)] + ["sp"]
    diffs = [f"{names[i]}: unicorn={u[0][i]:08x} ndsrc={t[0][i]:08x}" for i in range(14) if u[0][i] != t[0][i]]
    if u[1] != t[1]:
        diffs.append(f"nzcv: unicorn={u[1]:04b} ndsrc={t[1]:04b}")
    if u[2] != t[2]:
        first = next(i for i in range(DUMP_LEN) if u[2][i] != t[2][i])
        diffs.append(f"memory differs at {DATA + first:08x}")
    assert not diffs, "\n".join(diffs)
