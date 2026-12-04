"""Finding NitroSDK functions in a game by their code.

A few SDK functions must be replaced in every game (thread context switching: the
runtime runs NitroSDK threads as host coroutines). They are written in assembly in the
SDK, so their instructions are the same in every game that uses them; only literal-pool
offsets and branch offsets differ, and those are masked.

The signatures were assembled from the NitroSDK sources as reconstructed by the
pret/pokediamond decompilation (lib/NitroSDK/src/OS_context.c, OS_irqHandler.c) and
checked against New Super Mario Bros. For OS_IrqHandler_ThreadSwitch only the tail is
used (its first instructions are scheduled differently across SDK versions); the hook
goes on its last instruction, where the thread switch proper starts.
"""

SIGNATURES = {
    "OS_SaveContext": (
        [0xe92d4001, 0xe2800048, 0xe59f1000, 0xe12fff31, 0xe8bd4001, 0xe2801000, 0xe10f2000, 0xe4812004, 0xe3a000d3, 0xe121f000, 0xe581d040, 0xe121f002, 0xe3a00001, 0xe8817fff, 0xe28f0008, 0xe581003c, 0xe3a00000, 0xe12fff1e],
        [0xffffffff, 0xffffffff, 0xfffff000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff]),
    "OS_LoadContext": (
        [0xe92d4001, 0xe2800048, 0xe59f1000, 0xe12fff31, 0xe8bd4001, 0xe10f1000, 0xe3c1101f, 0xe38110d3, 0xe121f001, 0xe4901004, 0xe16ff001, 0xe590d040, 0xe590e03c, 0xe8d07fff, 0xe1a00000, 0xe25ef004],
        [0xffffffff, 0xffffffff, 0xfffff000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff]),
    "OS_IrqHandler_ThreadSwitch": (
        [0xe3510000, 0x1afffffe, 0xe3a03092, 0xe121f003, 0xe49df004, 0xe59c0004, 0xe1510000, 0x0afffffe, 0xe59c300c, 0xe3530000, 0x0afffffe, 0xe92d1003, 0xe1a0e00f, 0xe12fff13, 0xe8bd1003, 0xe58c1004],
        [0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff]),
    "OS_IrqHandler_ThreadSwitch_old": (
        [0xe3510000, 0x1afffffe, 0xe3a03092, 0xe121f003, 0xe49df004, 0xe59c0008, 0xe1510000, 0x0afffffe, 0xe59c3010, 0xe3530000, 0x0afffffe, 0xe92d1003, 0xe1a0e00f, 0xe12fff13, 0xe8bd1003, 0xe58c1008],
        [0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff]),
}

# name -> (hook line template, offset of the hooked instruction from the match)
HOOKS = {
    "OS_SaveContext": ("func {addr:#010x} arm hle_os_save_context", 0),
    "OS_LoadContext": ("func {addr:#010x} arm hle_os_load_context", 0),
    "OS_IrqHandler_ThreadSwitch": ("at   {addr:#010x} arm hle_os_irq_thread_switch pop_return", -1),
    # older SDKs: OSThreadInfo.current at +8 instead of +4 (Super Mario 64 DS, 2004)
    "OS_IrqHandler_ThreadSwitch_old": ("at   {addr:#010x} arm hle_os_irq_thread_switch_old pop_return", -1),
}


def find(img, name):
    """All addresses where signature `name` matches (ARM, word aligned)."""
    words, masks = SIGNATURES[name]
    first_w, first_m = words[0] & masks[0], masks[0]
    hits = []
    for seg in img.segments:
        data = seg.data
        n = len(words)
        for off in range(0, len(data) - 4 * n + 1, 4):
            if int.from_bytes(data[off:off + 4], "little") & first_m != first_w:
                continue
            if all(int.from_bytes(data[off + 4 * i:off + 4 * i + 4], "little") & m == w & m
                   for i, (w, m) in enumerate(zip(words, masks))):
                hits.append(seg.base + off)
    return hits


def auto_hooks(img, log=print):
    """Hook lines (hooks.txt format) for the SDK functions found in the game."""
    lines = []
    for name, (tmpl, off) in HOOKS.items():
        hits = find(img, name)
        if name.endswith("_old") and not hits:
            continue   # only one of the two layouts exists in a game
        if len(hits) != 1:
            if not (name == "OS_IrqHandler_ThreadSwitch" and find(img, name + "_old")):
                log(f"sdk: {name}: {len(hits)} matches, not hooked")
            continue
        n = len(SIGNATURES[name][0])
        addr = hits[0] + (4 * (n - 1) if off == -1 else off)
        lines.append(tmpl.format(addr=addr) + f"   # {name} (found by signature)")
        log(f"sdk: {name} at {addr:#010x}")
    return lines
