"""Function discovery.

Functions are keyed by (address, thumb). Seeds: the entry point, an optional symbol
list, and (optionally) code pointers found in literal pools that land on a function
prologue. Every BL/BLX target becomes a function. A function body is everything
reachable from its entry through fall-through and non-linking branches, except that a
branch onto another function's entry is a tail call. Discovery repeats until the set of
entries is stable, so that tail calls are classified with the final entry set.
"""
from ..arm import decode_at
from ..arm.insn import COND_AL, SP, LR
from .flow import classify, is_call_pattern, is_pc_relative_jump


class Function:
    def __init__(self, addr, thumb, name=None, prefix="fn"):
        self.addr = addr
        self.thumb = thumb
        self.name = name
        self.prefix = prefix
        self.insns = {}        # addr -> Insn
        self.labels = set()    # addresses that need a C label
        self.calls = set()     # (addr, thumb) direct call targets
        self.tails = set()     # (addr, thumb) tail-call targets
        self.code_ptrs = set() # code addresses loaded from literal pools (bit 0 = Thumb)
        self.ext_calls = set() # direct calls outside the image (static module -> overlay)
        self.notes = []

    @property
    def key(self):
        return (self.addr, self.thumb)

    @property
    def cname(self):
        return f"{self.prefix}_{self.addr:08x}_{'t' if self.thumb else 'a'}"

    @property
    def guest_ptr(self):
        return self.addr | (1 if self.thumb else 0)


def _is_prologue(image, addr, thumb):
    ins = decode_at(image, addr, thumb)
    if ins is None or ins.cond != COND_AL:
        return False
    return ins.kind == "block" and not ins["load"] and ins["rn"] == SP and LR in ins["regs"] and ins["wb"]


def _explore(image, fn, entries, scan_pointers, extra_seeds, max_insns=200000, bounds=None):
    fn.insns.clear(); fn.labels.clear(); fn.calls.clear(); fn.tails.clear()
    work = [fn.addr]
    seen = set()
    while work:
        a = work.pop()
        while True:
            if a in seen:
                break
            if a != fn.addr and ((a, fn.thumb) in entries or (bounds and not (bounds[0] <= a < bounds[1]))):
                # fell through / branched into another function: tail call
                fn.tails.add((a, fn.thumb))
                break
            ins = decode_at(image, a, fn.thumb)
            if ins is None:
                fn.notes.append(f"ran out of image at {a:08x}")
                break
            seen.add(a)
            fn.insns[a] = ins
            if len(fn.insns) > max_insns:
                raise RuntimeError(f"{fn.cname}: runaway discovery")
            if scan_pointers and ins.kind == "mem" and "abs" in ins.f and ins["load"] and ins["size"] == 4:
                v = image.r32(ins["abs"])
                if v is not None and image.is_code(v & ~1):
                    fn.code_ptrs.add(v)
                    th = bool(v & 1)
                    # an odd pointer into code is a Thumb code pointer; an even one must
                    # land on an ARM prologue to be trusted
                    if th and decode_at(image, v & ~1, True) is not None:
                        extra_seeds.add((v & ~1, True))
                    elif not th and v % 4 == 0 and _is_prologue(image, v, False):
                        extra_seeds.add((v, False))
            kind, data = classify(ins, image, decode_at)
            cond = ins.cond != COND_AL
            if kind == "goto":
                t = data
                if (t, fn.thumb) in entries and t != fn.addr:
                    fn.tails.add((t, fn.thumb))
                elif image.is_code(t):
                    fn.labels.add(t)
                    work.append(t)
                if not cond:
                    break
            elif kind == "call":
                if image.is_code(data[0]):
                    fn.calls.add(data)
                else:
                    fn.ext_calls.add(data)   # into an overlay (not part of this image)
            elif kind == "table":
                for s in data[1]:
                    fn.labels.add(s)
                    work.append(s)
                if not cond:
                    break
            elif kind == "ijump" and (is_call_pattern(ins, image, decode_at) or is_pc_relative_jump(ins)):
                pass   # indirect call, or a jump into the code that follows: keep decoding
            elif kind in ("ret", "ijump", "stop") and not cond:
                break
            a = ins.next
    return fn


def _plausible(image, addr, thumb, limit=64):
    """Straight-line decode from addr reaches a return or an unconditional transfer
    without hitting anything undecodable: cheap evidence that addr starts code."""
    from .flow import is_return
    a = addr
    for _ in range(limit):
        ins = decode_at(image, a, thumb)
        if ins is None or ins.kind == "undef":
            return False
        if ins.cond == COND_AL and (is_return(ins) or (ins.kind == "b" and not ins["link"]) or ins.kind == "bx"):
            return True
        a = ins.next
    return False


def _scan_data_pointers(image, funcs, region=None):
    """Code pointers stored in data (vtables, callback tables): every aligned word outside
    the instructions discovered so far. Odd values into code are Thumb pointers, even ones
    ARM pointers; both must look like the start of code (see _plausible)."""
    covered = set()
    for f in funcs:
        for a, ins in f.insns.items():
            covered.add(a & ~3)
            covered.add((a + ins.size - 1) & ~3)
    found = set()
    for seg in image.segments:
        if region and not (region[0] <= seg.base < region[1]):
            continue
        for off in range(0, len(seg.data) - 3, 4):
            a = seg.base + off
            if a in covered:
                continue
            v = int.from_bytes(seg.data[off:off + 4], "little")
            t = v & ~1
            if not image.is_code(t):
                continue
            if v & 1:
                if _plausible(image, t, True):
                    found.add((t, True))
            elif v % 4 == 0 and (_is_prologue(image, v, False) or _plausible(image, v, False)):
                found.add((v, False))
    return found


def discover(image, seeds=(), names=None, scan_pointers=True, log=print, region=None, prefix="fn"):
    """region: (start, end) to restrict discovery to (an overlay); targets outside it are
    left to the caller's other namespaces."""
    names = names or {}
    inside = (lambda k: region[0] <= k[0] < region[1]) if region else (lambda k: True)
    entries = set() if region else {(image.entry, image.entry_thumb)}
    entries.update(k for k in seeds if inside(k))
    funcs = {}
    for rnd in range(50):
        extra = set()
        found = set()
        for key in sorted(entries):
            fn = funcs.get(key) or Function(key[0], key[1], names.get(key), prefix)
            funcs[key] = fn
            _explore(image, fn, entries, scan_pointers, extra, bounds=region)
            found |= fn.calls
            found |= {t for t in fn.tails if image.is_code(t[0])}
        new = {k for k in (found | extra) - entries if inside(k)}
        if not new and scan_pointers:
            new = {k for k in _scan_data_pointers(image, funcs.values(), region) - entries if inside(k)}
            if new:
                log(f"data scan: {len(new)} code pointers outside discovered code")
        log(f"discovery round {rnd}: {len(entries)} functions, {len(new)} new")
        if not new:
            break
        entries |= new
    # final pass with the stable entry set
    for key in sorted(entries):
        if key not in funcs:   # added by the last round when the round limit was reached
            funcs[key] = Function(key[0], key[1], names.get(key), prefix)
        _explore(image, funcs[key], entries, False, set(), bounds=region)
    return [funcs[k] for k in sorted(entries)]


def at_function_start(image, addr):
    """Heuristic for an even code pointer: an ARM prologue, or the instruction before it
    ends a function (BX LR, POP {..PC}, LDR PC,[SP],#4, unconditional B), possibly
    followed by that function's literal pool."""
    if addr % 4:
        return False
    if _is_prologue(image, addr, False):
        return True
    if decode_at(image, addr, False) is None:
        return False
    # walk back over a literal pool (small numbers and addresses) to the previous code
    for k in range(1, 17):
        w = image.r32(addr - 4 * k)
        if w is None:
            return False
        if (w == 0xE12FFF1E or (w & 0xFFFF8000) == 0xE8BD8000 or w == 0xE49DF004
                or (w & 0xFF000000) == 0xEA000000):
            return True
        if not (w < 0x10000 or (w >> 24) in (0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07)):
            return False
    return False
