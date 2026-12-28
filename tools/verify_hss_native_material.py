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
    "type-11 wrapper getter": (0x3807a50, "60018052c0035fd6"),
    "default material getter": (0x216e50, "000440f9c0035fd6"),
    "type-8 wrapper getter": (0x38020c0, "00018052c0035fd6"),
    "type-7 metadata links": (0x484938, "3f210071ac080054291900513f0d007142e7ff54141840f9540e00b4801640f9000e00b4"),
    "type-7 key dispatcher": (0x4849e8, "08ed45f909604039080140f90825098b087d40f900013fd6"),
    "type-7 material table selection": (0x484a1c, "891a40b9a83240923f01086b8d070054891240f92011088b"),
    "actor component material route": (0x2fee818, "083941f9481700b4089940f9a8031ff8e81600b4a04300d1e88354971f180071601600541f04007121160054"),
    "actor holder RTTI direct return": (0xb199b0, "297541f9280900363f0009eb81000054fd7b41a9ff830091ff0f5fd6"),
    "actor component kind getter": (0x50f7f8, "080040f98a3802b0080140f94af946f91f010aebc103005428c1bf3848040036002840b9"),
    "special actor body kind": (0x2feeb88, "08a940f9080940b9081500121f110071400d0054"),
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
    "Bullet manager pointer": (0x386ba38, "68ad009008412e91080140f9086140f9009d40f9"),
    "Bullet manager synchronous update": (0x3857568, "00000291b1350e94750e40f974420091bf0214eba0000054a00a40f97f530094"),
    "Bullet manager releases its semaphore": (0x385759c, "21008052fd7bc3a8ff2303d5a6350e14"),
    "Bullet manager semaphore calls": (0x3be4c30, "b08300d0113642f910a2119120021fd6b08300d0113a42f910c2119120021fd6"),
    "Bullet update": (0x386c380, "7f2303d5ff0305d1eb2b0c6de9230d6d"),
    "Bullet capsule dispatch": (0x386c514, "cf840594"),
    "Bullet contact receiver binding": (0xc42994, "410540f93f0308eb28339f9a087d0b9b206968f84aa9b094"),
    "Bullet contact receiver accessor": (0x386cec0, "009840f9c0035fd6"),
    "Bullet contact receiver copy call": (0x386c9c8, "082140f900013fd6e10314aae20315aae303162a693bfe97"),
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
receiver_slots = struct.unpack_from("<4Q", data, 0x4bcb998 - data_mem)
if receiver_slots != (0x37fbd80, 0x37fbd90, 0x4e1c90, 0x37fbd60):
    parser.error("unexpected Hookshot contact receiver vtable")
print("Verified Hookshot contact receiver vtable: main+0x4bcb998")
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
# Type-8 getter is distinct from the three hard-coded function IDs above;
# the native lookup calls it, then uses the general shape-key walker.
if struct.unpack_from("<4Q", data, 0x482eee8-data_mem) != (0x172d1e0,0x199dfb4,0x199e05c,0x1638c00):
    parser.error("observed target raw shape vtable mismatch")
if struct.unpack_from("<Q", data, 0x4c21bd8-data_mem)[0] != 0x4d05260:
    parser.error("type-7 material dispatcher GOT mismatch")
print("Verified 16 native geometry families and the type-7 native material table path.")

# The actor-holder cast returns the same pointer for the specified RTTI
# token. The component kind fast path is restricted to a known cast slot.
for holder_vt in (0x4b0cd10, 0x4b3b980):
    if struct.unpack_from("<2Q", data, holder_vt-data_mem) != (0xb19990, 0x30108c0):
        parser.error("actor holder vtable mismatch")
if struct.unpack_from("<Q", data, 0x4c182e8-data_mem)[0] != 0x4d62038:
    parser.error("actor holder RTTI token mismatch")
for addr in (0x4ae2188, 0x4c20df0):
    if struct.unpack_from("<Q", data, addr-data_mem)[0] != 0x919b30:
        parser.error("actor collision component cast mismatch")
print("Verified actor holder cast, component kind read, and native material fallback route.")
