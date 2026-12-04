# Roadmap

Done: CPU translation, overlays, threads (coroutines), interrupts, timers, PXI FIFO with
an HLE ARM7 (handshake, sound driver), card bus and saves, DMA, 2D and 3D software
renderers, input. On the PSP: GU output of both screens, audio thread, overlay code
loaded on demand. NSMB is playable on the PC (docs/STATUS.md). Next, in rough order:

## 1. Speed on the PSP
Done: 3D and most 2D on the GE (hle/psp/ge3d_psp.c, ge2d_psp.c), screens drawn 1:1 into
VRAM and scaled, fast GX FIFO DMA, cheaper geometry engine. Measured in PPSSPP
(PSP-1000 mode, 333 MHz), DS frames per second: menus 60, level 1-1 60 (logic; about half
the frames are drawn), World 1 map ~29, intro cutscene 16-30.
Left:
* the geometry engine on the CPU (gx.c) is now the main cost in 3D-heavy scenes
  (~4000 lit vertices per frame on the map): give the GE object-space vertices and the
  matrices (GE transform + lighting) instead of transforming on the CPU, or use the VFPU;
* engines with windows, affine rotation or bitmap BGs still use the CPU renderer;
* sound mixing on the Media Engine.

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
