# Roadmap

What exists is the CPU half of the problem. A game boots through NitroSDK's start-up
code and then needs the DS hardware it talks to. In rough order:

## 1. Verify on a real ROM and on the PSP
* Translate a real game (NSMB A2DE is a good target: its decomp provides `symbols.txt`)
  and run it on the PC until the first unimplemented thing. Fix what the CPU side gets
  wrong; record every unknown call target as a seed or a discovery improvement.
* Build with pspdev and run in PPSSPP / on hardware. The PSP platform layer
  (`hle/psp/`) and `mk/Makefile.psp` are written but have not been built yet.

## 2. Code size (critical for the PSP-1000)
Measured on clang-compiled test code, MIPS output is ~11x the ARM size and ~21x the
Thumb size. NSMB's ARM9 is ~580 KB, so that would not fit in the 24 MB a PSP-1000 game
gets. Next levers:
* keep the page-table base and the context pointer in callee-saved registers
  (fewer reloads per access);
* a non-inlined `rt_r32`/`rt_w32` variant for cold functions (profile-guided);
* drop the callee-saved push/pop pairs of ABI functions (their values never reach
  anyone: the caller keeps its own copies);
* narrow the return-address guard to a debug build;
* treat literal-pool constant addresses (I/O registers) directly.

## 3. Overlays
Several overlays share one address range. Plan: translate each overlay into its own
function namespace (`fn_<ovl>_<addr>`), give each overlay its own dispatch table, and
HLE NitroSDK's `FS_LoadOverlay` / `FS_StartOverlay` so the runtime knows which overlay
is mapped where; direct calls into an overlay region go through the dispatcher.

## 4. Threads
NitroSDK switches threads from the IRQ return path (`OS_RescheduleThread`) by saving
and restoring register contexts. Run each guest thread as a coroutine (one host
context per thread, switch at the SDK's context-switch functions, hooked by name or
address) — the approach PS2RC documents for the EE kernel.

## 5. Graphics
* 2D engines A/B (BG layers, sprites, affine): render with the PSP GE as textured
  quads; per-scanline effects (HDMA-style scroll tables) need special handling.
* 3D engine: GX command FIFO → GE display lists (geometry is fixed-point; the PSP GE
  takes floats or 16-bit fixed vertex formats).
* VRAM bank mapping (VRAMCNT) instead of the flat buffers in `runtime/nds_mem.c`.
* Screen layout on 480×272: top screen scaled, bottom screen on a button toggle or side by side.

## 6. ARM7 and sound
Don't translate the ARM7: HLE it. The ARM9 talks to it through the IPC FIFO with
NitroSDK's PXI protocol (sound, touch screen, RTC, firmware, Wi-Fi). Implement the
sound driver commands (SSEQ/SBNK/SWAR playback) on the PSP audio hardware, possibly
on the Media Engine.

## 7. Input, saves, files
Pad → KEYINPUT/EXTKEYIN, touch emulation with the analog stick, card backup (EEPROM /
flash) to a file, the ROM file system (FAT/FNT) served from the user's ROM.
