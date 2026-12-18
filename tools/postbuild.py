# Sets LARGEADDRESSAWARE on the 32-bit host and fixes PE checksums.
import sys, pefile
for path in sys.argv[1:]:
    pe = pefile.PE(path)
    if pe.FILE_HEADER.Machine == 0x14c:
        pe.FILE_HEADER.Characteristics |= 0x20
    pe.OPTIONAL_HEADER.CheckSum = pe.generate_checksum()
    data = pe.write()
    pe.close()
    open(path, 'wb').write(data)
    p2 = pefile.PE(path)
    print(path, "machine=0x%x" % p2.FILE_HEADER.Machine, "LAA=%s" % bool(p2.FILE_HEADER.Characteristics & 0x20),
          "checksum_ok=%s" % p2.verify_checksum())
