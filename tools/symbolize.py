"""Symbolize ndsrc backtraces: replaces fn_XXXXXXXX_[at] by names from ds-decomp symbols.txt files.

usage: gdb -p PID -batch -ex "thread apply all bt" | python3 tools/symbolize.py SYMBOLS_DIR
"""
import glob
import re
import sys


def load(root):
    syms = {}
    for f in glob.glob(f"{root}/**/symbols.txt", recursive=True):
        for line in open(f):
            m = re.match(r"(\S+)\s+kind:function\((\w+)[^)]*\)\s+addr:0x([0-9a-f]+)", line)
            if m:
                syms.setdefault(int(m.group(3), 16), m.group(1))
    return syms


def main():
    syms = load(sys.argv[1]) if len(sys.argv) > 1 else {}
    for line in sys.stdin:
        print(re.sub(r"fn_(?:o\d{3}_)?([0-9a-f]{8})_[at]",
                     lambda m: f"{m.group(0)}<{syms.get(int(m.group(1), 16), '?')}>", line.rstrip()))


if __name__ == "__main__":
    main()
