"""ndsrc init --decomp: symbol files are found in a ds-decomp style config folder."""
import os
from ndsrc.project import decomp_symbols


def _touch(path, text="main kind:function(arm,size=0x4) addr:0x02000800\n"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def test_finds_arm9_autoloads_and_overlays(tmp_path):
    arm9 = tmp_path / "config" / "A2DE" / "arm9"
    _touch(str(arm9 / "symbols.txt"))
    _touch(str(arm9 / "itcm" / "symbols.txt"))
    _touch(str(arm9 / "autoload_2" / "symbols.txt"))
    _touch(str(arm9 / "overlays" / "ov000" / "symbols.txt"))
    files, ovl = decomp_symbols(str(tmp_path), "A2DE")
    names = [os.path.relpath(f, str(arm9)) for f in files]
    assert names[0] == "symbols.txt"
    assert sorted(names[1:]) == [os.path.join("autoload_2", "symbols.txt"), os.path.join("itcm", "symbols.txt")]
    assert ovl == str(arm9 / "overlays")


def test_other_game_or_no_config(tmp_path):
    _touch(str(tmp_path / "config" / "A2DE" / "arm9" / "symbols.txt"))
    assert decomp_symbols(str(tmp_path), "AMCE") is None
    assert decomp_symbols(str(tmp_path / "nothing"), "A2DE") is None
