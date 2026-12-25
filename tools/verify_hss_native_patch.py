#!/usr/bin/env python3
"""Check generated IPS32 observer branches, ranges and pass-through paths.
Optional locally dumped executable verifies the original instructions."""
import argparse
import struct
from pathlib import Path

SITES = (0x39CB48C, 0x490458)
STUBS = (0x3BE6D60, 0x3BE6EB0)
SLOTS = (0x4E2A088, 0x4E2A090)
ORIGINAL = (0x3948F3E8, 0xF9404394)
PREVIOUS = (0x97749918, 0xD63F0100)
ARGS = ((0x910AC3E0, 0xAA1903E1), (0x910AC3E0, 0xAA1803E1, 0xAA1503E2))

def read_ips(path):
    data = Path(path).read_bytes()
    assert data.startswith(b"IPS32")
    records = {}
    pos = 5
    while data[pos:pos+4] != b"EEOF":
        offset, size = struct.unpack_from(">IH", data, pos)
        assert size and offset >= 0x100
        main = offset - 0x100
        pos += 6
        assert all(main + size <= a or main >= a + len(b)
                   for a, b in records.items()), "overlapping patch records"
        records[main] = data[pos:pos+size]
        pos += size
    assert pos + 4 == len(data)
    return records

def word(b, i=0): return struct.unpack_from("<I", b, i)[0]
def sign(v, n): return (v ^ (1 << (n-1))) - (1 << (n-1))
def dest(insn, at): return at + 4*sign(insn & 0x3ffffff, 26)

def check(patch, exe=None):
    records = read_ips(patch)
    assert records[0x3BE6A00][:8] == b"OOTGZ\0\0\0"
    assert word(records[0x3BE6A00], 8) == 19
    for i, (site, stub, slot) in enumerate(zip(SITES, STUBS, SLOTS)):
        assert word(records[site]) >> 26 == 0b000101
        assert dest(word(records[site]), site) == stub
        code = records[stub]
        assert stub + len(code) <= 0x3BE7000
        assert word(code) == 0xA9BF47F0  # save x16 x17
        adrp, ldr, cbz = (word(code, i) for i in (4, 8, 12))
        assert adrp & 0x9f00001f == 0x90000010
        pages = sign(((adrp >> 5) & 0x7ffff) << 2 | ((adrp >> 29) & 3), 21)
        assert ldr & 0xffc003ff == 0xf9400210
        assert ((stub+4) & ~0xfff) + (pages << 12) + (((ldr >> 10) & 0xfff)*8) == slot
        assert cbz & 0xff00001f == 0xb4000010
        assert stub + 12 + 4*sign((cbz >> 5) & 0x7ffff, 19) == stub + len(code) - 12
        assert word(code, len(code)-12) == 0xA8C147F0
        assert word(code, len(code)-8) == ORIGINAL[i]
        assert dest(word(code, len(code)-4), stub + len(code)-4) == site + 4
        assert code.count(struct.pack("<I", 0xD63F0200)) == 1  # blr x16
        call_offset = code.index(struct.pack("<I", 0xD63F0200))
        args = struct.pack("<" + "I"*len(ARGS[i]), *ARGS[i])
        assert code[call_offset-len(args):call_offset] == args
        if exe is not None:
            # This accepts the decompressed dump layout with .text at file +0x100.
            assert word(exe, 0x100+site-4) == PREVIOUS[i]
            assert word(exe, 0x100+site) == ORIGINAL[i]
        print(f"Observer site {site:#x}: route {stub:#x}, {len(code)} bytes, slot {slot:#x}; fallback OK")
    assert 0x39CE0E4 not in records and 0x39CE2A4 not in records and 0x39CDB24 not in records and 0x37FA224 not in records and 0x189066C not in records
    print("1.0.0 patch verified")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("patch", type=Path)
    parser.add_argument("--executable", type=Path)
    parser.add_argument("--other-patch", type=Path)
    args = parser.parse_args()
    check(args.patch, args.executable.read_bytes() if args.executable else None)
    if args.other_patch:
        other = read_ips(args.other_patch)
        assert all(site not in other for site in SITES)
        assert word(other[0x3C46400], 8) == 19
        print("1.1.1 patch verified: no native HSS hooks")
