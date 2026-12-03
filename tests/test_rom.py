"""End to end: build a tiny .nds with ndspy, translate it with the CLI, build the PC
runner with mk/Makefile.host and boot it through the HLE layer."""
import os
import subprocess
import sys

import ndspy.rom
from harness import assemble, ROOT

PROGRAM = """
_start:
    push {r4-r6, lr}
    ldr r4, =0x04000280      @ hardware divider: 100 / 7
    mov r0, #0
    strh r0, [r4]
    mov r0, #100
    str r0, [r4, #0x10]
    mov r0, #7
    str r0, [r4, #0x18]
    ldr r5, [r4, #0x20]
    mvn r0, #49              @ SWI Div: -50 / 3
    mov r1, #3
    swi 0x090000
    add r5, r5, r0
    ldr r3, =table           @ indirect Thumb call through a table
    ldr r3, [r3]
    mov r0, r5
    blx r3
    mov r6, sp               @ banked SP round trip
    msr cpsr_c, #0xD2
    ldr sp, =0x027E0F00
    msr cpsr_c, #0xDF
    cmp sp, r6
    addne r0, r0, #1000
    pop {r4-r6, pc}
table:
    .word tfunc + 1
    .code 16
tfunc:
    movs r1, #3
    muls r0, r1, r0
    adds r0, #1
    bx lr
"""


def test_rom_end_to_end(tmp_path):
    code = assemble(PROGRAM, base=0x02000000)
    rom = ndspy.rom.NintendoDSRom()
    rom.name = b"NDSRCTEST"
    rom.idCode = b"NDST"
    rom.arm9 = code + b"\0" * (-len(code) % 4)
    rom.arm9RamAddress = 0x02000000
    rom.arm9EntryAddress = 0x02000000
    nds = tmp_path / "t.nds"
    rom.saveToFile(str(nds))

    out = tmp_path / "build"
    env = dict(os.environ, PYTHONPATH=ROOT)
    r = subprocess.run([sys.executable, "-m", "ndsrc", "rom", str(nds), "-o", str(out)],
                       capture_output=True, text=True, env=env)
    assert r.returncode == 0, r.stdout + r.stderr
    r = subprocess.run(["make", "-s", "-f", os.path.join(ROOT, "mk/Makefile.host"), f"OUT={out}"],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    r = subprocess.run([str(out / "ndsrc_host"), str(out / "nds_image.bin"), str(nds), str(tmp_path / "save.bin")],
                       capture_output=True, text=True, timeout=20)
    assert r.returncode == 0, r.stderr
    assert "entry point returned, r0=fffffffb" in r.stderr, r.stderr
