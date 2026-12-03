"""HLE hooks: replace guest code with C.

File format, one hook per line (comments with '#'):
  func <addr> <arm|thumb> <c_function>
      the whole guest function is replaced by `void c_function(NdsCtx *ctx)`, which
      works on ctx->r[] directly (the call site writes everything back first)
  at <addr> <arm|thumb> <c_function> <then>
      inside whatever function contains <addr>, the instruction there is replaced by a
      call to c_function; <then> says what follows:
        continue     carry on with the next instruction
        return       return from the guest function (BX LR)
        pop_return   return through `LDR PC, [SP], #4`
Hooked functions are always treated as not following the calling convention.
"""


class Hooks:
    def __init__(self):
        self.funcs = {}   # (addr, thumb) -> c name
        self.ats = {}     # addr -> (thumb, c name, then)

    @property
    def c_names(self):
        return sorted(set(self.funcs.values()) | {v[1] for v in self.ats.values()})


def load_hooks(paths):
    h = Hooks()
    for path in paths:
        with open(path) as f:
            for n, line in enumerate(f, 1):
                parts = line.split("#", 1)[0].split()
                if not parts:
                    continue
                kind, addr, mode = parts[0], int(parts[1], 0), parts[2] == "thumb"
                if kind == "func" and len(parts) == 4:
                    h.funcs[(addr, mode)] = parts[3]
                elif kind == "at" and len(parts) == 5 and parts[4] in ("continue", "return", "pop_return"):
                    h.ats[addr] = (mode, parts[3], parts[4])
                else:
                    raise ValueError(f"{path}:{n}: bad hook line")
    return h
