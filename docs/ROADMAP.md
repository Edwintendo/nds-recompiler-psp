# Roadmap

Done: CPU translation, overlays, threads (coroutines), interrupts, timers, PXI FIFO with
an HLE ARM7 (handshake, sound driver), card bus and saves, DMA, 2D and 3D software
renderers, input. On the PSP: GU output of both screens, audio thread, overlay code
loaded on demand. NSMB is playable on the PC (docs/STATUS.md). Next, in rough order:

## 1. Speed on the PSP
Measured in PPSSPP (PSP-1000 mode, 333 MHz): the game code itself takes ~6 ms per DS
frame; the software 2D renderer takes ~60 ms for both screens, so the PSP manages
12-38 DS frames per second depending on the scene (frames are skipped to keep up).
* 2D engines on the GE: BG layers and sprites as textured quads from a tile cache
  (decoded from VRAM when it changes), priorities through draw order and depth,
  blending with the GE blend unit. Per-line effects (scroll tables written in HBlank)
  need a CPU fallback.
* 3D engine on the GE: GX display lists translated to GE commands instead of the
  software rasteriser.
* Sound mixing on the Media Engine.

## 2. Memory (PSP-1000)
24 MB in all. Now: EBOOT 3.5 MB of code (static module, -Os) + 7.6 MB of data (4 MB
is DS main RAM), 10 MB heap for overlay code and buffers, the rest for thread stacks.
The biggest overlays (stage code, ~2.3 MB of MIPS) fit; less MIPS per ARM instruction
would leave room for caching recently used overlays:
* keep the page-table base and the context pointer in callee-saved registers;
* a non-inlined memory access variant for cold functions;
* drop push/pop pairs of ABI functions whose values never reach anyone.

## 3. Missing hardware
Touch screen input (analog stick as a cursor), windows (WININ/WINOUT), mosaic, the
OBJ window, shadow polygons, fog, edge marking, display capture, sound capture /
reverb channels, direct sound channels (SETUP_CHANNEL_*).

## 4. Threads
Done as coroutines. On the PSP each coroutine is a kernel thread handed the CPU with
semaphores; a hand-written context switch (like PS2RC's) would be cheaper.
