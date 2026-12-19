"""Check a PSP .prx import table: every library's stubs must not overlap the next one's."""
import struct, sys
d = open(sys.argv[1], 'rb').read()
phoff, = struct.unpack_from('<I', d, 0x1c)
seg = struct.unpack_from('<8I', d, phoff)
base, mi = seg[1], seg[3]
stub, stubend = struct.unpack_from('<II', d, mi + 4 + 28 + 12)
libs, o = [], stub
while o < stubend:
    nameva, ver, flags, esz, vc, fc, nids, funcs = struct.unpack_from('<IHHBBHII', d, base + o)
    libs.append((funcs, funcs + 8 * fc, d[base + nameva:d.index(b'\0', base + nameva)].decode()))
    o += esz * 4
libs.sort()
bad = [(a[2], b[2]) for a, b in zip(libs, libs[1:]) if a[1] > b[0]]
print('BROKEN: overlapping stubs ' + str(bad) if bad else 'import table OK')
