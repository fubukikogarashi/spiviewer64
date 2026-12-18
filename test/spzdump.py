import struct, sys
b = open(sys.argv[1], 'rb').read()
assert b[:4] == b'SPZ1'
ver, thumb, bg, n = struct.unpack_from('<IIII', b, 4); i = 20
ents = []
for _ in range(n):
    kl, = struct.unpack_from('<I', b, i); i += 4
    key = b[i:i+kl].decode('utf-8'); i += kl
    size, time, flags, dl = struct.unpack_from('<QQII', b, i); i += 24
    data = b[i:i+dl]; i += dl
    ents.append((key, size, time, flags, dl, data[:2] == b'\xff\xd8'))
print(f"version={ver} thumb={thumb} bg={bg:06X} entries={n} filesize={len(b)}")
for e in ents[: int(sys.argv[2]) if len(sys.argv) > 2 else 5]: print("  ", e)
if len(sys.argv) > 3: print("keys:", sorted(e[0] for e in ents))
