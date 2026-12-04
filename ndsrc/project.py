"""Game projects: one folder per game, made by `ndsrc init` and built by `ndsrc build`.

  games/<CODE>/
    project.toml     settings (ROM, symbol files, pack, EBOOT title)
    rom.nds          your ROM (never leaves this folder)
    patches/         your own work: hooks.txt + C files replacing or extending game code;
                     kept across retranslations
    generated/       everything made from the ROM: gen/*.c (translated code),
                     nds_image.bin, report.txt and the build objects; rebuilt at will
    dist/psp/PSP/GAME/<CODE>/   ready to copy to the memory stick
    dist/pc/         the PC build (Linux / WSL), for debugging

The tool's own knowledge about a game (HLE hook addresses) lives in packs/<CODE>/ of
this repository; a project uses it when project.toml names it.
"""
import os
import re
import shutil
import subprocess
import sys

try:
    import tomllib
except ImportError:      # Python < 3.11
    tomllib = None

TOOL_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


# ---- project.toml (small subset of TOML: tables, strings, booleans, string lists) ----
def _parse_toml(text):
    if tomllib:
        return tomllib.loads(text)
    data = {}
    table = data
    for line in text.splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("["):
            table = data.setdefault(line.strip("[]").strip(), {})
            continue
        k, v = (x.strip() for x in line.split("=", 1))
        if v.startswith("["):
            table[k] = re.findall(r'"([^"]*)"', v)
        elif v in ("true", "false"):
            table[k] = v == "true"
        else:
            table[k] = v.strip('"')
    return data


def load_project(path):
    with open(os.path.join(path, "project.toml"), encoding="utf-8") as f:
        cfg = _parse_toml(f.read())
    cfg.setdefault("game", {})
    cfg.setdefault("translate", {})
    cfg.setdefault("psp", {})
    return cfg


TEMPLATE = '''# NDSRC project: {title} ({code})
# Paths are relative to this folder.

[game]
code = "{code}"
title = "{title}"
rom = "rom.nds"

[translate]
# Tool pack with HLE hooks for this game (packs/<name>/hooks.txt in the NDSRC repo).
pack = "{pack}"
# Symbol files help find every function (ds-decomp "symbols.txt" or a plain list of
# addresses), for example from a decompilation project of this game.
symbols = []
# Folder with ovNNN/symbols.txt for the overlays (ds-decomp layout), or "".
overlay_symbols = ""
# true: do not assume the ARM calling convention (slower code, for odd games).
exact = false

[psp]
title = "{title}"
'''

PATCH_README = '''Your own code for this game. It survives retranslation (generated/ does not).

hooks.txt   one line per hook (format in ndsrc/hooks.py of the NDSRC repo), e.g.
              func 0x0201234 arm my_function
            replaces the game's function at 0x0201234 with my_function from a .c file
            here. Rerun `ndsrc build` after editing this file (it retranslates).

seeds_found.txt
            written by the game (next to the EBOOT, or in dist/pc) when it reaches code
            that was not translated; copy it here and build again. seeds.txt works the
            same for addresses you add by hand ("0x02012345 arm" per line).

*.c         compiled into both the PC and the PSP build. Write the functions named in
            hooks.txt as  void my_function(NdsCtx *ctx)  (#include "nds_rt.h"); guest
            registers are ctx->r[0..15], guest memory goes through rt_r32 / rt_w32 etc.
'''


def decomp_symbols(decomp, code):
    """Symbol files of a ds-decomp style decompilation (config/<CODE>/arm9/...):
    (list of symbols.txt for the ARM9 and its autoloads, overlays folder or None)."""
    arm9 = os.path.join(decomp, "config", code, "arm9")
    if not os.path.isdir(arm9):
        return None
    files = [os.path.join(arm9, "symbols.txt")] if os.path.exists(os.path.join(arm9, "symbols.txt")) else []
    for d in sorted(os.listdir(arm9)):   # autoloads: itcm, dtcm, autoload_N
        f = os.path.join(arm9, d, "symbols.txt")
        if d != "overlays" and os.path.exists(f):
            files.append(f)
    ovl = os.path.join(arm9, "overlays")
    return files, (ovl if os.path.isdir(ovl) else None)


def _set_decomp(path, decomp, code):
    """Point the project's symbol settings at a decompilation's config."""
    found = decomp_symbols(decomp, code)
    if not found:
        print(f"{decomp}: no config/{code}/arm9 (ds-decomp layout) found; symbols not set")
        return
    files, ovl = found
    rel = lambda p: os.path.relpath(os.path.abspath(p), os.path.abspath(path)).replace(os.sep, "/")
    toml = os.path.join(path, "project.toml")
    with open(toml, encoding="utf-8") as f:
        text = f.read()
    text = re.sub(r"(?m)^symbols = .*$", "symbols = [" + ",".join(f'"{rel(x)}"' for x in files) + "]", text)
    text = re.sub(r"(?m)^overlay_symbols = .*$", f'overlay_symbols = "{rel(ovl) if ovl else ""}"', text)
    with open(toml, "w", encoding="utf-8") as f:
        f.write(text)
    n = 0
    for x in files + ([os.path.join(ovl, d, "symbols.txt") for d in os.listdir(ovl)] if ovl else []):
        if os.path.exists(x):
            with open(x, encoding="utf-8", errors="replace") as f:
                n += sum("kind:function" in line for line in f)
    print(f"symbols from {decomp}: {len(files)} files" + (", overlays" if ovl else "") + f", {n} functions")


def init(rom, games_dir="games", name=None, decomp=None):
    import ndspy.rom
    r = ndspy.rom.NintendoDSRom.fromFile(rom)
    code = r.idCode.decode("ascii", "replace").strip("\0") or "GAME"
    title = r.name.decode("ascii", "replace").strip("\0").strip() or code
    path = os.path.join(games_dir, name or code)
    if os.path.exists(os.path.join(path, "project.toml")):
        if decomp:
            _set_decomp(path, decomp, code)
        else:
            print(f"{path} already exists: nothing done")
        return path
    os.makedirs(os.path.join(path, "patches"), exist_ok=True)
    shutil.copyfile(rom, os.path.join(path, "rom.nds"))
    pack = code if os.path.isdir(os.path.join(TOOL_DIR, "packs", code)) else ""
    with open(os.path.join(path, "project.toml"), "w", encoding="utf-8") as f:
        f.write(TEMPLATE.format(code=code, title=title.replace('"', "'"), pack=pack))
    with open(os.path.join(path, "patches", "README.txt"), "w", encoding="utf-8") as f:
        f.write(PATCH_README)
    open(os.path.join(path, "patches", "hooks.txt"), "a").close()
    if decomp:
        _set_decomp(path, decomp, code)
    print(f"project {path}: {title} ({code})" + (f", pack {pack}" if pack else ", no pack for this game yet"))
    return path


def _newest(paths):
    t = 0
    for p in paths:
        if os.path.isdir(p):
            for root, _, files in os.walk(p):
                for f in files:
                    t = max(t, os.path.getmtime(os.path.join(root, f)))
        elif os.path.exists(p):
            t = max(t, os.path.getmtime(p))
    return t


def build(path, psp=True, pc=False, jobs=None, retranslate=False):
    cfg = load_project(path)
    g, tr = cfg["game"], cfg["translate"]
    code = g.get("code", "GAME")
    rom = os.path.join(path, g.get("rom", "rom.nds"))
    gen_dir = os.path.join(path, "generated")
    patches = os.path.join(path, "patches")
    hooks = []
    if tr.get("pack"):
        ph = os.path.join(TOOL_DIR, "packs", tr["pack"], "hooks.txt")
        if os.path.exists(ph):
            hooks.append(ph)
    if not hooks:
        # no pack for this game: SDK functions found by their code (ndsrc/sdk.py)
        auto = os.path.join(gen_dir, "auto_hooks.txt")
        if not os.path.exists(auto) or os.path.getmtime(auto) < _newest([rom, os.path.join(TOOL_DIR, "ndsrc")]):
            from .nds import load_rom
            from .sdk import auto_hooks
            os.makedirs(gen_dir, exist_ok=True)
            lines = auto_hooks(load_rom(rom, log=lambda *x: None))
            with open(auto, "w") as f:
                f.write("# generated by ndsrc build (no pack for this game)\n" + "\n".join(lines) + "\n")
        hooks.append(auto)
    if os.path.exists(os.path.join(patches, "hooks.txt")):
        hooks.append(os.path.join(patches, "hooks.txt"))
    symbols = [os.path.join(path, s) for s in tr.get("symbols", [])]
    # addresses the runtime met without a translation (seeds_found.txt copied here)
    for extra in ("seeds.txt", "seeds_found.txt"):
        if os.path.exists(os.path.join(patches, extra)):
            symbols.append(os.path.join(patches, extra))

    # 1) translate when the inputs changed
    report = os.path.join(gen_dir, "report.txt")
    # the translator itself counts as an input: a newer NDSRC translates again
    inputs = [rom, os.path.join(path, "project.toml"), os.path.join(TOOL_DIR, "ndsrc")] + hooks + symbols
    if retranslate or not os.path.exists(report) or _newest(inputs) > os.path.getmtime(report):
        from .__main__ import main as translate
        args = ["rom", rom, "-o", gen_dir]
        for s in symbols:
            args += ["--symbols", s]
        for h in hooks:
            args += ["--hooks", h]
        if tr.get("overlay_symbols"):
            args += ["--overlay-symbols", os.path.join(path, tr["overlay_symbols"])]
        if tr.get("exact"):
            args.append("--exact")
        print("translating...")
        if translate(args):
            return 1
    else:
        print("translation up to date")

    jobs = str(jobs or os.cpu_count() or 1)
    common = [f"OUT={os.path.abspath(gen_dir)}", f"PATCHES={os.path.abspath(patches)}"]

    # 2) PSP
    if psp:
        title = cfg["psp"].get("title", g.get("title", code))
        rc = subprocess.call(["make", "-f", os.path.join(TOOL_DIR, "mk", "Makefile.psp"), f"-j{jobs}",
                              f"TITLE={title}"] + common, cwd=TOOL_DIR)
        if rc:
            return rc
        dist = os.path.join(path, "dist", "psp", "PSP", "GAME", code)
        if os.path.isdir(os.path.join(dist, "ovl")):
            shutil.rmtree(os.path.join(dist, "ovl"))
        os.makedirs(dist, exist_ok=True)
        pspout = os.path.join(gen_dir, "psp")
        for f in ("EBOOT.PBP", "syms.txt"):
            shutil.copyfile(os.path.join(pspout, f), os.path.join(dist, f))
        shutil.copytree(os.path.join(pspout, "ovl"), os.path.join(dist, "ovl"))
        shutil.copyfile(os.path.join(gen_dir, "nds_image.bin"), os.path.join(dist, "nds_image.bin"))
        shutil.copyfile(rom, os.path.join(dist, "game.nds"))
        print(f"PSP: copy {os.path.join(path, 'dist', 'psp', 'PSP')} to the root of the memory stick")

    # 3) PC
    if pc:
        rc = subprocess.call(["make", "-f", os.path.join(TOOL_DIR, "mk", "Makefile.host"), f"-j{jobs}"] + common,
                             cwd=TOOL_DIR)
        if rc:
            return rc
        dist = os.path.join(path, "dist", "pc")
        os.makedirs(dist, exist_ok=True)
        shutil.copy2(os.path.join(gen_dir, "ndsrc_host"), os.path.join(dist, "ndsrc_host"))
        shutil.copyfile(os.path.join(gen_dir, "nds_image.bin"), os.path.join(dist, "nds_image.bin"))
        print(f"PC: cd {dist} && ./ndsrc_host nds_image.bin ../../rom.nds save.bin")
    return 0


def go(target, games_dir="games", jobs=None, decomp=None):
    """One step: a ROM gets a project (once), a project gets built. The path of the PSP
    output is written to games/.last_dist for scripts (ndsrc.bat opens it)."""
    if os.path.isdir(target) and os.path.exists(os.path.join(target, "project.toml")):
        path = target
    else:
        import ndspy.rom
        code = ndspy.rom.NintendoDSRom.fromFile(target).idCode.decode("ascii", "replace").strip("\0") or "GAME"
        path = os.path.join(games_dir, code)
        if not os.path.exists(os.path.join(path, "project.toml")) or decomp:
            init(target, games_dir, decomp=decomp)
    rc = build(path, psp=True, pc=False, jobs=jobs)
    if rc == 0:
        os.makedirs(games_dir, exist_ok=True)
        with open(os.path.join(games_dir, ".last_dist"), "w") as f:
            f.write(os.path.join(path, "dist", "psp").replace("/", "\\") + "\n")
    return rc
