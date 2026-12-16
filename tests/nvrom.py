"""A video BIOS laid out like an NVIDIA GeForce GTX 1660 Ti's: a BIT table with its version and a DCB with a
DisplayPort, an HDMI and a DVI-D output. tests/nvbios/check.c makes the same one in C.
usage: python3 -I tests/nvrom.py OUT.rom"""
import struct
import sys


def rom():
    r = bytearray(0x10000)
    r[0:3] = bytes([0x55, 0xaa, 0x80])
    r[0x18:0x1a] = struct.pack('<H', 0x40)  # the PCI data structure: NVIDIA, 2182, VGA, 64 KB, x86, the last image
    r[0x40:0x58] = b'PCIR' + struct.pack('<HHHHB3BHHBBH', 0x10de, 0x2182, 0, 0x18, 0, 0, 0, 3, 0x80, 0, 0, 0x80, 0)
    r[0x100:0x10c] = bytes([0xff, 0xb8, ord('B'), ord('I'), ord('T'), 0, 0, 1, 12, 6, 2, 0])
    r[0x10c:0x118] = struct.pack('<BBHHBBHH', ord('B'), 1, 4, 0x200, ord('i'), 2, 0x26, 0x220)
    r[0x220:0x225] = bytes([0x00, 0x20, 0x16, 0x90, 0x4c])
    r[0x36:0x38] = struct.pack('<H', 0x400)
    r[0x400:0x416] = struct.pack('<BBBBHI10xH', 0x41, 27, 5, 8, 0x500, 0x4edcbdcb, 0x600)
    r[0x41b:0x43f] = struct.pack('<9I', 6 | 8 << 4 | 0xf << 8 | 1 << 24, 1 << 4,
                                 2 | 2 << 4 | 0xf << 8 | 1 << 12 | 2 << 24, 1 << 4,
                                 2 | 1 << 4 | 0xf << 8 | 2 << 12 | 4 << 24, 3 << 4, 0xf, 0, 0xe)
    r[0x600:0x610] = bytes([0x40, 5, 3, 4, 0, 0x46, 0, 0, 0, 0x61, 0, 0, 0, 0x31, 0, 0])
    assert len(r) == 0x10000
    return bytes(r)


if __name__ == '__main__':
    with open(sys.argv[1], 'wb') as f:
        f.write(rom())
