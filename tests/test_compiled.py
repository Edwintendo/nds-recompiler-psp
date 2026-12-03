"""Compiler-generated code (clang, -mcpu=arm946e_s): ARM, Thumb and mixed ARM/Thumb builds of
tests/c/prog.c must give the same registers and memory as Unicorn. Rebuild with tests/c/build.sh."""
import os
import pytest
from harness import run_unicorn, run_translated, BASE

HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "c")


@pytest.mark.parametrize("variant,thumb", [("arm", False), ("thumb", True), ("mixed", False)])
def test_compiled_program(variant, thumb):
    with open(os.path.join(HERE, f"prog_{variant}.bin"), "rb") as f:
        code = f.read()
    u = run_unicorn(code, BASE, thumb, [], b"", 0)
    t = run_translated(code, BASE, thumb, [], b"", 0)
    assert u[0][0] == t[0][0], f"return value: unicorn={u[0][0]:08x} ndsrc={t[0][0]:08x}"
    assert u[2] == t[2], "output memory differs"
    assert u[0][13] == t[0][13], "sp differs"
