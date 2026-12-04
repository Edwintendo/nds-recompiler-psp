# Status: New Super Mario Bros. (USA/Australia, A2DE)

Translated with the NSMB-Decomp symbol files (static, ITCM, DTCM, autoloads and the
131 overlays) and `packs/A2DE/hooks.txt`:

| | |
|---|---|
| Functions | 3,326 static + 12,489 in overlays |
| Translation | ~75 s; generated C 86 MB |
| PC build | ~5 min with all cores |
| MIPS code (psp-gcc -O2) | static module 5.3 MB for 548 KB of ARM; overlays ~9x their ARM size |

What happens when it runs on the PC:

1. `_start` / NitroSDK start-up, autoload, BSS, `OS_Init`.
2. PXI handshake with the HLE ARM7 (IPCSYNC), PXI FIFO.
3. Card: save memory identified and read through `CARDi_Request` (hooked, `save.bin`);
   ROM reads through the emulated card bus (B7 commands) and DMA.
4. Touch screen init (hooked: accepted, no touch input).
5. Sound: SND_Init and command lists accepted by the HLE ARM7 (no audio).
6. Threads: main, card, sound, idle and the game thread, as coroutines.
7. `App::gameLoop` runs every scene so far tried: Nintendo logo, title screen and
   "Select a Game" menu, file select, the intro cutscene (3D), the World 1 map (3D),
   the "World 1-1" intro and **level 1-1 itself**: Mario runs, jumps, the timer counts
   down, an enemy kills him and the game goes back to the map with one life less.

Video: 2D engines A/B (text, affine and extended BGs, sprites, blending, master
brightness) and a software 3D renderer (geometry engine, all texture formats, toon /
highlight shading, alpha test and blending), all on the CPU. Timers 0-3 run on a
virtual clock (frames plus a small step per timer read), which is what OS_GetTick and
OS alarms need.

Not there yet: audio (commands are accepted, nothing plays), touch input, PSP display
output and per-scene overlay loading on the PSP (all overlays together are ~25 MB of
MIPS).

Debugging on the PC: `NDSRC_PRESS="frame:mask[:len],..."` (DS key bits), `NDSRC_SHOT_EVERY`
+ `NDSRC_SHOT_DIR` (PPM screenshots of both screens), `NDSRC_MAX_FRAMES`,
`NDSRC_PROF=a:b` (indirect-call profile over a frame range), `NDSRC_TRACE_THREADS`.

Hooks currently needed (see `packs/A2DE/hooks.txt`): thread switching (3), card backup
requests (1), touch screen (3).

Workarounds that are generic, not NSMB-specific: shared work area filled like the
BIOS/ARM7 do (ROM header, chip ID, user settings with touch calibration), PXI tag 7
(sound) protocol, card bus, DMA immediate / card / GX FIFO timings, divider/sqrt.
