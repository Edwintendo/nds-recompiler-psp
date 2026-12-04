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

## 5. Robustness (open problems found with more games)
* **Time in busy waits.** Virtual time only moves on halts (and a little on timer reads),
  so a loop that polls a flag set by an alarm, VBlank or the ARM7 can wait forever.
  Egg of Time (Chrono Trigger DS recomp, github.com/power-pudu/egg-of-time, DESIGN.md)
  runs emulated time on the host clock and catches events up at backward branches.
  Estimating time from work instead (count backedges or interrupt unmasks, end the frame
  after N frames' worth) cannot tell a long job from a wait: in NSMB it ended a frame in
  the middle of a heap clear (Heap -> 0x02066e98) and the VBlank handler then crashed on
  half-built heap state, even with a 16-frame margin. The host-clock way works but makes
  test runs non-deterministic (screenshots by frame number); still open.
* **Custom ARM7 drivers.** Super Princess Peach talks to its own sound driver on PXI
  tag 7 (not NitroSDK SND) and waits for it; it would need that driver reimplemented,
  from a disassembly of the game's ARM7 binary.
* **Mario Kart DS** reaches its main menu, but the menu scene never updates (the scene
  manager at 0x021653b8 stays on scene 0); cause unknown.
* Function lists from ds-decomp (`--decomp`) remove most seed learning; games without a
  decompilation could run `dsd init` on the ROM to get the same files.
