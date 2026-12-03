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
7. `App::gameLoop` runs; the first scene (overlay 9) is created and starts drawing 3D
   models through `Ns_3dDrawableDraw` → `MI_SendGXCommandAsyncFast`.

**Where it stops:** a GX FIFO interrupt arrives after the SDK has removed its handler
(a null handler is called). The cause is that the FIFO is modelled as always empty, so
its level-triggered "less than half full" interrupt is always asserted. The fix comes
with the 3D engine: a FIFO with a real fill level (it drains as the renderer consumes
commands).

Hooks currently needed (see `packs/A2DE/hooks.txt`): thread switching (3), card backup
requests (1), touch screen (3).

Workarounds that are generic, not NSMB-specific: shared work area filled like the
BIOS/ARM7 do (ROM header, chip ID, user settings with touch calibration), PXI tag 7
(sound) protocol, card bus, DMA immediate / card / GX FIFO timings, divider/sqrt.
