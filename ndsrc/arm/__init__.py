from .insn import Insn
from .decode import decode_arm
from .thumb import decode_thumb


def decode_at(image, addr, thumb):
    """Decode the instruction at addr in the given state; None if outside the image."""
    if thumb:
        h = image.r16(addr)
        if h is None:
            return None
        return decode_thumb(h, addr, image.r16(addr + 2))
    w = image.r32(addr)
    if w is None:
        return None
    return decode_arm(w, addr)
