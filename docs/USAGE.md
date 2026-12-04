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

## With Docker (Windows, macOS, Linux)

Once:

```
docker build -t ndsrc docker
```

Then, from the repository folder (PowerShell uses `${PWD}`, cmd uses `%cd%`):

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
make the result much more complete (and give functions their real names in the
generated C). In `project.toml`:

```
[translate]
symbols = ["../../decomp/config/A2DE/arm9/symbols.txt"]
overlay_symbols = "../../decomp/config/A2DE/arm9/overlays"
```

## Which games work

* NitroSDK games (nearly every commercial DS game) are the target. ARM9 code is
  translated; the ARM7 is replaced by HLE (sound, touch, card, firmware).
* A new game usually needs a pack: the addresses of a few SDK functions that are hooked
  (thread switching, card backup requests, touch screen). `packs/A2DE/hooks.txt` is the
  example; the runtime stops with the address when it meets code it cannot run, and
  `docs/STATUS.md` shows how NSMB was brought up.
* Not supported yet: touch input, Wi-Fi, DSi-only games.

## Testing aids

PC (`dist/pc`): `NDSRC_PRESS`, `NDSRC_SHOT_EVERY` / `NDSRC_SHOT_DIR`, `NDSRC_WAV`,
`NDSRC_MAX_FRAMES` (see docs/STATUS.md). PSP: `press.txt` and `shot_every.txt` next to
the EBOOT; `ndsrc_log.txt` is written there too.
