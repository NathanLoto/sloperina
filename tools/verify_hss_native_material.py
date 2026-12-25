#!/usr/bin/env python3
"""Check the native material predicate against a local, uncompressed 1.0.0 NSO.

No executable is included. The script checks the NSO text hash and the
expected instructions before reporting the exact material/iterator rules.
"""
import argparse
import hashlib
import struct
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("nso", type=Path)
a = parser.parse_args()
blob = a.nso.read_bytes()
if blob[:4] != b"NSO0":
    parser.error("expected an NSO0 file")
fileoff, memoff, size = struct.unpack_from("<III", blob, 0x10)
if memoff != 0:
    parser.error("expected text at memory offset 0")
# Some emulator dumps retain the original compressed-header flags and
# offsets, but store the decompressed text immediately after the header.
# Accept either position ONLY when the entire text hash matches.
text = None
for start in dict.fromkeys((fileoff, 0x100)):
    candidate = blob[start:start+size]
    if len(candidate) == size and hashlib.sha256(candidate).digest() == blob[0xa0:0xc0]:
        text = candidate
        break
if text is None:
    parser.error("uncompressed text segment hash mismatch")
if blob[0x40:0x54].hex().upper() != "33FA6C2C23848282A77E8B88A0A93F4887C55920":
    parser.error("this executable is not the verified 1.0.0 build")
# Exact instruction fingerprints, deliberately not arbitrary code execution.
checks = {
    "material predicate": (0x2fe09d0, "08344039290280521f01096ae0079f1ac0035fd6"),
    "iterator pair skip": (0x6ce354, "8cb940792c0910372c2140398c050153"),
    "iterator combined skip": (0x6ce380, "adb9407929011f12ad011e12ad01092a"),
    "material-side selection": (0x2feea00, "1f010072a8018c9a"),
    "result calls predicate": (0x2feeb18, "e00315aaadc7ff97"),
    "body array initial state": (0x39cd8a8, "0800f0d2"),
    "body array initialization": (0x39cd8cc, "bf233ca9"),
    "body array cleanup": (0x39cdb4c, "bb035cf8bf831cb85b0100b4a8c35cb80801f837209300b002f17dd3e1031baa005041f9080040f9081140f900013fd6"),
    "body allocator free implementation": (0x1637694, "48af01d000204039e2031faa08e945f9030540f960001fd6"),
    "capsule configuration lookup": (0x37ff520, "c8a000b0011040bd082d41f9080140f9c80d00b4086140f9880d00b4002d42bd"),
    "stationary broadphase call": (0x39cda40, "880340f9080942f900013fd6"),
    "body ID resolver call": (0x39cda6c, "880340f9610340f9e0031caa088d40f900013fd6"),
    "native broadphase material filter": (0x39cda30, "e80308a988008052e0031caae89700b9"),
    "capsule radius lower bound": (0x37ff638, "010a211e2020201e440000542040201e"),
    "stationary narrow context constructor call": (0x39cb1bc, "e04308910d022b97"),
    "stationary narrow target local coordinates": (0x39cb284, "0490834f2590a34f4398834f84d4254e65d4244e"),
    "stationary narrow target metadata": (0x39cb3f8, "089040b9"),
    "stationary narrow invocation": (0x39cb488, "18997497"),
    "stationary narrow context cleanup": (0x39cb48c, "e8f34839a8000037e00f41f963e82697e01341f961e82697"),
    "stationary narrow first list": (0x39cb4a4, "e8ef48b9"),
    "stationary narrow second list": (0x39cb684, "e84f42b9"),
    "stationary narrow collector reset": (0x39bc850, "c8ffdfd21f2800391f0c00b9e87de8f21f2800b91f081a39080800f9c0035fd6"),
    "stationary narrow append after normal filter": (0x384b0c, "e00314aae10313aa41000094"),
    "stationary narrow collector cleanup": (0x39cb8cc, "209300f00809088b005041f902e97bd3080040f9081140f900013fd6"),
    "stationary target mode select minimum": (0x39cdb0c, "1f011a6b08b19a1a"),
    "motion mode getter": (0x386bb40, "00f840b9c0035fd6"),
    "shape handle raw getter": (0x5836e0, "000440f9c0035fd6"),
    "first processed pair converter": (0x39cb53c, "e0c30391e4031f2a0101148b760a0094"),
    "second processed pair converter": (0x39cb738, "e38b4ba9e0c30391e10319aae4031f2a2e0a0094e94301bd"),
    "first pair append target side": (0x39cb654, "600640f92100805224008052e2031f2ae30317aae5031f2aedbaf897"),
    "hookshot bullet constructor vtable reference": (0xc43580, "69fc01f029c10991c87e0ea9e81b00f9"),
    "hookshot contact set constructor and sort mode 3": (0xc435d4, "6f000094200600b468008052c07a00f9e123009108c000b9"),
    "mutex-protected target shape accessor": (0xa36e10, "7f2303d5fd7bbea9f44f01a9fd030091f30300aa00e000913aafc694741640f960e200913bafc694e00314aaf44f41a9"),
    "native sort mode dispatch": (0x37fa634, "08c040b91f050071a00100541f090071a02100541f0d0071202f0054"),
    "mode 3 fraction mask and comparison": (0x37fad24, "5f000d6a40000054c05140bd7f000d6a40000054215040bd0020211eca020054"),
    "broadphase bounds translation": (0x37ff6b4, "420c40bd502c40bd471c40bd0028301e"),
}
for name, (addr, signature) in checks.items():
    expected = bytes.fromhex(signature)
    if text[addr:addr+len(expected)] != expected:
        parser.error(f"{name} mismatch at {addr:#x}")
    print(f"Verified {name}: main+{addr:#x}")
print("Native static material predicate: (word_at_material_plus_0xC & 0x1100) != 0")
print("Processed pair iterator: skip entry bit 1 or pair+0x5C bit 2; material +0x38 if entry bit 0, else +0x28.")
print("Actor-specific overrides and the independent contact-selection logic are not reproduced by this predicate.")
print("Private array: initial {data=0, size=0, capacity_flags=0x80000000}; native query returns ordered 64-bit IDs.")
print("Cleanup uses allocator global main+0x4C322A0, slot +0x20, capacity * 8 bytes, only for non-null owned data.")

# The emulator dump can be memory-aligned; verify the complete data
# segment hash before reading relocated-vtable addends from its bytes.
data_file,data_mem,data_size=struct.unpack_from("<III",blob,0x30)
data=None
for start in dict.fromkeys((data_file,data_mem+0x100)):
    candidate=blob[start:start+data_size]
    if len(candidate)==data_size and hashlib.sha256(candidate).digest()==blob[0xe0:0x100]:
        data=candidate
        break
if data is None:
    parser.error("uncompressed data segment hash mismatch")
slots=(0x1682864,0x39bc710,0x39bc7a0,0x39bc850,0x19604fc,0x16e9f68,0x3847a0,0x16e9f64)
off=0x4bed630-data_mem
if not (0<=off<=len(data)-64) or struct.unpack_from("<8Q",data,off)!=slots:
    parser.error("stationary narrow collector vtable mismatch")
print("Verified stationary narrow collector vtable: main+0x4BED630, native filtered add at +0x30.")
print("Stationary narrow context: 0x30-byte private context, release +8 then +0x10 unless bit 0 at +0x2C.")
print("Both result collectors have 0x6A0-byte storage, 10 inline 0xA0 records, native heap growth; process x7 before x6.")

# Native target member-function table has route 0 for stationary targets.
if struct.unpack_from("<8Q",data,0x4bee758-data_mem)!=(0x39caf30,0,0x39cb960,0,0x39cc240,0,0x39cce20,0):
    parser.error("stationary route dispatch table mismatch")
print("Verified native dispatch table and stationary selection, both pair converters, mode-3 comparator.")


# Verify the exact vtable table used by the geometry-only route. Read
# the C++ definitions, so this check cannot silently drift from them.
import re
pipeline = (Path(__file__).resolve().parent.parent / "src/game/hss_native_pipeline.hpp").read_text()
families = re.findall(r"\{(0x[0-9a-f]+),(0x[0-9a-f]+),(0x[0-9a-f]+),(0x[0-9a-f]+),(true|false)\}", pipeline)
if len(families) != 16:
    parser.error(f"expected 16 concrete shape families, got {len(families)}")
for family in families:
    vt, kind, getter, offset = (int(x, 16) for x in family[:4])
    for slot, expected in ((0x10, kind), (0x18, 0x216e50), (0x20, 0x37fd1b0),
                           (0x28, 0x37fd1c0), (0x60, getter)):
        if struct.unpack_from("<Q", data, vt + slot - data_mem)[0] != expected:
            parser.error(f"shape family {vt:#x} slot {slot:#x} mismatch")
    if struct.unpack_from("<II", text, getter) != (0xf9400000 | ((offset//8)<<10), 0xd65f03c0):
        parser.error(f"shape getter at {getter:#x} is not the expected single load")
    print(f"Verified shape family {vt:#x}: handle +{offset:#x}, material enabled={family[4]}")
print("Verified 16 native geometry families; material decoder stays limited to the original three.")
