# Roadmap

Done: CPU translation, overlays, threads (coroutines), interrupts, PXI FIFO with an HLE
ARM7 (handshake, sound command lists), card bus and saves, DMA (immediate, card, GX
FIFO), PSP build verified in PPSSPP (PSP-1000 mode). NSMB reaches its first scene
(docs/STATUS.md). Next, in rough order:

## 1. GX FIFO with a fill level, then the 3D renderer
The always-empty FIFO keeps the "less than half full" interrupt asserted, which is what
stops NSMB now. Model the FIFO (256 entries, drained by the renderer), then decode the
geometry commands (matrices, vertices, polygon attributes, textures) into GE display lists.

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

## 3. Overlays on the PSP
Overlays translate fine but all of NSMB's (~25 MB of MIPS) cannot be linked into one
EBOOT for a PSP-1000. Build each overlay (or group) as a PRX and load/unload it when the
game loads the overlay (hook FS_LoadOverlay / FS_UnloadOverlay), registering its
dispatch table with the runtime.

## 4. Threads
Done as coroutines. On the PSP each coroutine is a kernel thread handed the CPU with
semaphores; a hand-written context switch (like PS2RC's) would be cheaper.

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
