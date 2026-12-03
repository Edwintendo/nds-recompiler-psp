"""Guest code image: a list of segments (address -> bytes) the translator reads from.

An image comes either from a .nds ROM (see nds.py) or from a raw binary given
with its load address (tests, homebrew experiments).
"""
import struct


class Segment:
    def __init__(self, base, data, name="", code=True):
        self.base = base
        self.data = bytes(data)
        self.name = name
        self.code = code   # False for pure data / BSS-like blocks

    @property
    def end(self):
        return self.base + len(self.data)

    def __contains__(self, a):
        return self.base <= a < self.end

    def __repr__(self):
        return f"<Segment {self.name} {self.base:08x}-{self.end:08x}>"


class Image:
    def __init__(self, segments, entry, entry_thumb=False):
        self.segments = list(segments)
        self.entry = entry
        self.entry_thumb = entry_thumb

    def seg(self, a):
        for s in self.segments:
            if a in s:
                return s
        return None

    def is_code(self, a):
        s = self.seg(a)
        return s is not None and s.code

    def r16(self, a):
        s = self.seg(a)
        if s is None or a + 2 > s.end:
            return None
        return struct.unpack_from("<H", s.data, a - s.base)[0]

    def r32(self, a):
        s = self.seg(a)
        if s is None or a + 4 > s.end:
            return None
        return struct.unpack_from("<I", s.data, a - s.base)[0]

    @classmethod
    def raw(cls, data, base, entry=None, thumb=False):
        return cls([Segment(base, data, "raw")], base if entry is None else entry, thumb)
