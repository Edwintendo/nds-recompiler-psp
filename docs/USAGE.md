# Using NDSRC

## Folder layout

```
nds-recompiler-psp/          this repository (the tool)
  ndsrc/                     translator (Python)
  runtime/, hle/             runtime and hardware emulation linked with every game
  packs/<CODE>/              what the tool knows about a game (HLE hooks), shared via git
  docker/                    build environment
  roms/                      put your ROMs here (ignored by git)
  games/<CODE>/              one project per game (ignored by git), see below
```

A game project, made by `ndsrc init`:

```
games/A2DE/
  project.toml               settings: symbol files, pack, EBOOT title
  rom.nds                    copy of your ROM
  patches/                   YOUR code: hooks.txt + .c files (kept across retranslations)
  generated/                 made from the ROM: gen/*.c, nds_image.bin, report.txt, objects
  dist/psp/PSP/GAME/A2DE/    copy dist/psp/PSP to the root of the memory stick
  dist/pc/                   PC build (Linux / WSL) for debugging
```

`generated/` is rewritten by every translation: do not edit it. Changes you want to keep
go to `patches/` (see `patches/README.txt` in a project).

## The easy way (Windows)

1. Install and start Docker Desktop.
2. Drag a `.nds` ROM onto `ndsrc.bat`.

The first run builds the Docker image (a few minutes) and the game (several minutes);
then Explorer opens `games/<CODE>/dist/psp`: copy its `PSP` folder to the root of the
memory stick. To rebuild after changing something, drag the `games/<CODE>` folder onto
`ndsrc.bat` (or the ROM again).

If the game stops with "no translated function", it has written `seeds_found.txt` next
to its EBOOT (or in `dist/pc`): copy that file into `games/<CODE>/patches/` and build
again. Each round teaches the translator code it could not find on its own (code reached
through addresses the game computes at run time).

## With Docker (Windows, macOS, Linux)

Once:

```
docker build -t ndsrc docker
```

Then, from the repository folder (PowerShell uses `${PWD}`, cmd uses `%cd%`):

```
docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc go roms/mygame.nds
```

`go` creates the project the first time and builds it; `init` and `build` do the two
steps separately:

```
docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc init roms/mygame.nds
docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc build games/A2DE -j8
```

`build` translates only when the ROM, `project.toml` or the hooks changed, then compiles
only what changed. `--retranslate` forces a translation, `--pc` also builds the PC
version (needs glibc: Linux or WSL, not the Docker image).

## Without Docker (Linux / WSL)

Install pspdev (https://pspdev.github.io), Python 3 and `pip install -r requirements.txt`,
then run the same commands without the `docker run ...` prefix.

## Symbol files

The translator finds functions by itself, but symbol files from a decompilation project
make the result much more complete: every function is known before the game runs (no
learning through seeds_found.txt) and gets its real name in the generated C.

Decompilations made with ds-decomp (dsd) keep them in `config/<CODE>/arm9/`. Give the
decompilation's folder once and NDSRC finds the files (ARM9, autoloads and overlays):

```
python -m ndsrc init GAME.nds --decomp ../nsmb-decomp
python -m ndsrc go games/A2DE --decomp ../nsmb-decomp     # also works on a project
```

Some decompilations with these files: NSMB (A2DE), Super Mario 64 DS (tangOS-decomps),
Dragon Quest IX. Without a decompilation, running `dsd init` on your own ROM writes the
same files. By hand, in `project.toml`:

```
[translate]
symbols = ["../../decomp/config/A2DE/arm9/symbols.txt"]
overlay_symbols = "../../decomp/config/A2DE/arm9/overlays"
```

## Which games work

* NitroSDK games (nearly every commercial DS game) are the target. ARM9 code is
  translated; the ARM7 is replaced by HLE (sound, touch, card, firmware).
* Games need no pack: the SDK functions that must be replaced (thread context switching)
  are found by their code (`ndsrc/sdk.py`, signatures built from the NitroSDK sources of
  the pret/pokediamond decompilation), and the ARM7 services games use (card backup /
  saves, touch screen, sound) are emulated at the PXI level, as the real ARM7 answers
  them. NSMB runs this way to its levels. A pack (`packs/<CODE>/hooks.txt`) is still
  read when there is one, for game-specific fixes.
* Not supported yet: touch input, Wi-Fi, DSi-only games.

## Testing aids

PC (`dist/pc`): `NDSRC_PRESS`, `NDSRC_SHOT_EVERY` / `NDSRC_SHOT_DIR`, `NDSRC_WAV`,
`NDSRC_MAX_FRAMES` (see docs/STATUS.md). PSP: `press.txt` and `shot_every.txt` next to
the EBOOT; `ndsrc_log.txt` is written there too.
