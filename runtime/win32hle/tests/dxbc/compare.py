"""compare.py OURS.txt FXC.asm: our listing of a shader beside fxc's (/Fc), line by line.

Indentation and spaces do not count; an immediate l(...) counts by its values: fxc prints a float
to six places and an integer in decimal or hex, ours are the bits, and a float matches within the
six places. Exit 1 at the first difference, saying where."""
import re
import struct
import sys

IMM = re.compile(r'(?<![A-Za-z_0-9])([ld])\(([^)]*)\)')


def fxc_lines(path):
    out, on = [], False
    for line in open(path, encoding='latin-1'):
        line = line.rstrip()
        if re.match(r'^(vs|ps|gs|hs|ds|cs)_\d_\d$', line):
            on = True
        if on and line and not line.startswith('//'):
            out.append(line.strip())
    return out


def ours_lines(path):
    return [l.strip() for l in open(path, encoding='latin-1') if l.strip()]


ICB = re.compile(r'\{\s*([^{}]*?)\}')


def split(line):
    vals = []
    if line.startswith('dcl_immediateConstantBuffer') or line.startswith('{'):
        line = ICB.sub(lambda m: 'l(' + m.group(1) + ')', line)    # its vec4s: values as immediates
    def take(m):
        vals.append((m.group(1), [v.strip() for v in m.group(2).split(',')]))
        return m.group(1) + '#'
    return re.sub(r'\s+', '', IMM.sub(take, line)), vals


def value(text):
    """an fxc immediate: ('f', float) or ('i', bits)"""
    t = text.lower()
    if t.startswith('0x') or t.startswith('-0x'):
        return ('i', int(t, 16) & 0xFFFFFFFF)
    if any(c in t for c in '.e') or t in ('inf', '-inf', 'nan', '1.#inf00', '-1.#inf00', '1.#qnan0', '-1.#qnan0'):
        if '#inf' in t or t in ('inf', '-inf'):
            return ('f', float('-inf') if t.startswith('-') else float('inf'))
        if 'nan' in t:
            return ('f', float('nan'))
        return ('f', float(t))
    return ('i', int(t) & 0xFFFFFFFF)


def same_imm(ours, theirs):
    (ko, ours), (kt, theirs) = ours, theirs
    if ko != kt or len(ours) != len(theirs):
        return False
    if ko == 'd':                                         # doubles: ours as bits, fxc's as 1.000000l
        for o, t in zip(ours, theirs):
            f = struct.unpack('<d', struct.pack('<Q', int(o, 16)))[0]
            v = float(t.rstrip('lL'))
            if abs(f - v) > 5e-7 * max(1.0, abs(v)):
                return False
        return True
    for o, t in zip(ours, theirs):
        bits = int(o, 16) & 0xFFFFFFFF
        kind, v = value(t)
        if kind == 'i':
            if bits != v:
                return False
        else:
            f = struct.unpack('<f', struct.pack('<I', bits))[0]
            if v != v:
                if f == f:
                    return False
            elif abs(f - v) > 5e-7 * max(1.0, abs(v)):
                return False
    return True


def main():
    ours, theirs = ours_lines(sys.argv[1]), fxc_lines(sys.argv[2])
    for i, (a, b) in enumerate(zip(ours, theirs)):
        sa, va = split(a)
        sb, vb = split(b)
        if sa != sb or len(va) != len(vb) or not all(same_imm(x, y) for x, y in zip(va, vb)):
            print('%s line %d differs:\n  ours: %s\n  fxc:  %s' % (sys.argv[2], i + 1, a, b))
            return 1
    if len(ours) != len(theirs):
        print('%s: %d lines here, %d in fxc\'s' % (sys.argv[2], len(ours), len(theirs)))
        return 1
    print('same  %s (%d lines)' % (sys.argv[2].split('/')[-1], len(ours)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
