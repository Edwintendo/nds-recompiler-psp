# NDSRC — Nintendo DS (ARM9) static recompiler for the PSP

NDSRC translates the ARM9 program of a Nintendo DS game into C, then builds that C
together with a small runtime and a high-level-emulation (HLE) layer into a native
program: a PC binary for debugging, or a PSP homebrew `EBOOT.PBP`.

**Status: work in progress.** The CPU side is tested bit for bit against an ARM946E-S
model. New Super Mario Bros. (USA) translates completely (static module + all 131
overlays, ~15,800 functions) and is playable on the PC build: menus, the World 1 map
and level 1-1, with 2D and 3D graphics and sound (an HLE of the SDK's ARM7 sound
driver). The PSP build runs in PPSSPP in PSP-1000 mode with picture, sound and overlay
code loaded on demand, still well below full speed.
See [docs/STATUS.md](docs/STATUS.md) and [docs/ROADMAP.md](docs/ROADMAP.md).

## How it works

```
GAME.nds (yours)
   │  ndspy: header, BLZ decompression, autoload sections (ITCM/DTCM code)
   ▼
ndsrc translator (Python)
   decode ARM + Thumb ─► find functions ─► recover switch tables ─► liveness / ABI ─► C
   ▼
gen/*.c  +  nds_image.bin           (made on your machine, from your ROM: never share them)
   │  gcc (PC)  or  psp-gcc (PSP)
   ▼
runtime/  memory map (16 KB page table), dispatch, CP15, CPSR banking
hle/core/ BIOS SWIs, I/O registers (divider, sqrt, IRQ flags), IRQ delivery, boot
hle/host/ or hle/psp/  platform layer
```

* **One C function per guest function.** Direct `BL`/`BLX` are C calls; indirect calls go
  through a sorted dispatch table. Thumb is decoded into the same IR as ARM.
* **Registers in C locals.** r0-r14 and NZCV live in locals; only live state is loaded at
  entry and written back around calls. Functions that follow the ARM calling
  convention (detected by liveness analysis) get a trimmed write-back at direct calls.
* **Dead flags are not computed.** Flag liveness removes NZCV updates nobody reads.
* **Switch tables** are recovered by bounded evaluation of the code before the computed
  jump, so mwcc, gcc and clang shapes all work without per-compiler patterns.
* **Function discovery** follows calls from the entry point, a symbol file (the
  ds-decomp `symbols.txt` format used by DS decompilation projects, or a plain list),
  literal-pool pointers and code pointers found in data (vtables, callback tables).
* **Interrupts** are delivered at safe points: BIOS waits, CP15 wait-for-interrupt, CPSR
  and IME/IE writes, interrupt sources firing, and loop back-edges. The game's handler is
  called the way the ARM9 BIOS calls it.
* **Threads**: NitroSDK threads run as host coroutines (ucontext on the PC, PSP threads
  on the PSP); OS_SaveContext / OS_LoadContext and the IRQ-time switch are hooked.
* **Overlays** are translated into their own namespaces; the runtime recognises which
  overlay is in RAM by a hash of its first bytes. On the PSP each overlay's code is a
  separate relocatable object (`ovl/oNNN.o`) loaded from the memory stick while the
  overlay is in DS RAM and freed when it leaves, so memory use follows the game's.
* **Video**: software renderers for both 2D engines and the 3D engine; on the PSP the
  two screens are drawn by the GU from one BGR555 texture (L+R+Select changes layout).
* **Sound**: the ARM7 sound driver is replaced by a sequencer/mixer (`hle/core/snd.c`)
  that plays the game's SSEQ/SBNK/SWAR data straight from main RAM.
* **HLE hooks** replace guest functions or single instructions with C. Game-specific
  addresses live in a pack (`packs/<game code>/hooks.txt`).

## Use

On Windows with Docker Desktop: drag a `.nds` ROM onto `ndsrc.bat`. Otherwise:

```sh
docker build -t ndsrc docker
docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc init roms/GAME.nds      # -> games/<CODE>/
docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc build games/<CODE> -j8  # -> games/<CODE>/dist/
```

Copy `games/<CODE>/dist/psp/PSP` to the root of the memory stick. Each game project keeps
your own code in `patches/`, apart from the generated C. Full guide: [docs/USAGE.md](docs/USAGE.md).

Lower-level commands (what `build` runs):

```sh
python -m ndsrc rom GAME.nds -o build/game --symbols symbols.txt --hooks packs/A2DE/hooks.txt
make -f mk/Makefile.psp OUT=build/game        # or mk/Makefile.host for the PC build
```

`build/game/report.txt` lists the segments, the number of functions and overlays.
When the runtime reaches code it has no translation for, it stops and prints the
address; add it to a seeds file (`<address> [arm|thumb]`) and translate again.

Options: `--exact` disables the calling-convention assumption, `--no-scan` disables
pointer scanning, `--no-fold` keeps literal-pool loads as memory reads, `--overlays`
selects overlays (`all`, `none`, `0,9,12`).

Debugging (PC runner): `NDSRC_MAX_FRAMES=n` stops after n frames; `NDSRC_TRACE_THREADS=1`
logs every thread switch with the translated call chain; `NDSRC_TRACE_SND=1` dumps the
sound command lists; `NDSRC_TRACE_DMA=1` logs DMA starts. `tools/symbolize.py` turns
`fn_XXXXXXXX` names in a gdb backtrace into decomp symbol names.

## Tests

```sh
python -m pytest -n 8 tests
```

* `tests/test_cpu.py`: randomised and hand-written ARM/Thumb snippets (data processing
  with every shift form and condition, multiplies, DSP, loads/stores, LDM/STM across a
  page boundary, calls, tail calls, switch tables, ARM↔Thumb interworking), assembled
  with Keystone and compared register by register, flag by flag and byte by byte with
  Unicorn running as an ARM946.
* `tests/test_compiled.py`: a C program compiled by clang for `arm946e-s` in ARM, Thumb
  and mixed ARM/Thumb (switch tables, function pointers, vtables, recursion, 64-bit
  math), compared with Unicorn.
* `tests/test_rom.py`: builds a `.nds` with ndspy, runs the whole pipeline (CLI, Makefile,
  PC runner) and checks the HLE parts: hardware divider, BIOS `Div`, banked SP on mode
  switches, Thumb calls through a pointer table.

Unicorn performs unaligned `LDR` as a true unaligned load (ARMv6 style); the ARM946 (and NDSRC) rotate the aligned
word, so the tests avoid unaligned word loads.

## Layout

| Path | What |
|---|---|
| `ndsrc/arm/` | ARMv5TE and Thumb decoders, shared IR |
| `ndsrc/analysis/` | control flow, function discovery, switch-table recovery, liveness/ABI |
| `ndsrc/backend_c.py` | C emitter |
| `ndsrc/nds.py`, `ndsrc/symbols.py` | ROM loading, symbol/seed files |
| `runtime/` | context, memory map, dispatch, CPSR/CP15 |
| `hle/core/` | BIOS, I/O registers, interrupts, boot, threads, PXI/ARM7, card bus, saves, DMA |
| `packs/` | per-game hook files |
| `tools/` | debugging helpers |
| `hle/host/`, `hle/psp/` | platform layers |
| `mk/` | Makefiles for PC and PSP |

## Legal

NDSRC contains no game data and none may be distributed with it. Everything it produces
from a ROM (`gen/`, `nds_image.bin`, builds) is derived from that game: use it only with
games you own and do not share it.

## Acknowledgements

The overall approach (translate per function, HLE at the library level, debug on the PC
first, bit-exact tests against a reference CPU) follows the ideas documented by
[PS2RC](https://github.com/SandstoneDev/PS2RC) and N64Recomp. NDSRC contains no code
from either project.

## Legal and credits

NDSRC contains no game code or data. Everything it builds comes from a ROM you own:
do not distribute the generated `gen/` folder, `nds_image.bin`, overlay objects, EBOOTs
or anything else made from a ROM.

The game-specific symbol files used for NSMB come from the
[NSMB decompilation project](https://github.com/NSMB-Decomp/nsmb) and are not
part of this repository. PSP builds use the [pspdev](https://github.com/pspdev) toolchain.

This project was developed with AI assistance (Claude) and tested in PPSSPP.
