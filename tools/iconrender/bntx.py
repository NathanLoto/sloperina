"""Read and write the game's BNTX textures: block-linear (de)swizzle, ASTC / BC / RGBA8 decode,
and an RGBA8 sRGB texture written over a template file's layout."""
import struct
import numpy as np
import texture2ddecoder as t2d
from PIL import Image

# format high byte -> (block w, block h, bytes per block, decoder)
FORMATS = {
    0x0B: (1, 1, 4, 'rgba8'),
    0x1A: (4, 4, 8, 'bc1'), 0x1B: (4, 4, 16, 'bc2'), 0x1C: (4, 4, 16, 'bc3'),
    0x1D: (4, 4, 8, 'bc4'), 0x1E: (4, 4, 16, 'bc5'), 0x20: (4, 4, 16, 'bc7'),
    0x2D: (4, 4, 16, 'astc'), 0x2E: (5, 4, 16, 'astc'), 0x2F: (5, 5, 16, 'astc'),
    0x30: (6, 5, 16, 'astc'), 0x31: (6, 6, 16, 'astc'), 0x32: (8, 5, 16, 'astc'),
    0x33: (8, 6, 16, 'astc'), 0x34: (8, 8, 16, 'astc'), 0x35: (10, 5, 16, 'astc'),
    0x36: (10, 6, 16, 'astc'), 0x37: (10, 8, 16, 'astc'), 0x38: (10, 10, 16, 'astc'),
    0x39: (12, 10, 16, 'astc'), 0x3A: (12, 12, 16, 'astc'),
}


def div_up(a, b):
    return (a + b - 1) // b


def gob_addresses(width_blocks, height_blocks, bpp, block_height):
    """Byte address in block-linear memory of each (row, col) block, as an int array."""
    width_bytes = width_blocks * bpp
    gobs_x = div_up(width_bytes, 64)
    y = np.arange(height_blocks)[:, None]
    xb = (np.arange(width_blocks) * bpp)[None, :]
    rows_per_block = 8 * block_height
    addr = ((y // rows_per_block) * 512 * block_height * gobs_x
            + (xb // 64) * 512 * block_height
            + ((y % rows_per_block) // 8) * 512)
    xi = xb % 64
    yi = y % 8
    # Switch 2 (NVN2) order within a 512-byte GOB: bit 4 y0, 5 y1, 6 x4, 7 y2, 8 x5 (found by
    # decoding the game's icons; the Switch 1's is y0, x4, y1, y2, x5)
    addr = addr + (xi // 32) * 256 + (yi // 4) * 128 + ((xi % 32) // 16) * 64 + ((yi % 4) // 2) * 32 + (yi % 2) * 16 + (xi % 16)
    return addr


def surface_size(width_blocks, height_blocks, bpp, block_height):
    gobs_x = div_up(width_blocks * bpp, 64)
    rows = div_up(height_blocks, 8 * block_height) * 8 * block_height
    return gobs_x * 64 * rows


def deswizzle(data, width_blocks, height_blocks, bpp, block_height):
    addr = gob_addresses(width_blocks, height_blocks, bpp, block_height)
    buf = np.frombuffer(data, np.uint8)
    idx = addr[..., None] + np.arange(bpp)
    return buf[idx].reshape(height_blocks, width_blocks * bpp).tobytes()


def swizzle(linear, width_blocks, height_blocks, bpp, block_height):
    addr = gob_addresses(width_blocks, height_blocks, bpp, block_height)
    out = np.zeros(surface_size(width_blocks, height_blocks, bpp, block_height), np.uint8)
    src = np.frombuffer(linear, np.uint8).reshape(height_blocks, width_blocks, bpp)
    idx = addr[..., None] + np.arange(bpp)
    out[idx] = src
    return out.tobytes()


class Texture:
    pass


def read(path_or_data):
    """The file's textures (path or bytes)."""
    d = path_or_data if isinstance(path_or_data, (bytes, bytearray)) else open(path_or_data, 'rb').read()
    out = []
    i = d.find(b'BRTI')
    while i >= 0:
        t = Texture()
        t.off = i
        t.flags, t.dim, t.tile, t.swz, t.mips = struct.unpack_from('<BBHHH', d, i + 0x10)
        t.format, t.access, t.w, t.h, t.depth, t.array, t.bhlog2 = struct.unpack_from('<IIiiiii', d, i + 0x1C)
        t.image_size, t.align, t.channels, t.texdim = struct.unpack_from('<IIII', d, i + 0x50)
        name_off, _, mip_ptr = struct.unpack_from('<QQQ', d, i + 0x60)
        n = struct.unpack_from('<H', d, name_off)[0]
        t.name = d[name_off + 2:name_off + 2 + n].decode()
        t.mip_offsets = list(struct.unpack_from('<%dQ' % t.mips, d, mip_ptr))
        t.data = d
        out.append(t)
        i = d.find(b'BRTI', i + 4)
    return out


def decode(t):
    """Mip 0 as an RGBA PIL image."""
    bw, bh, bpp, kind = FORMATS[t.format >> 8]
    wb, hb = div_up(t.w, bw), div_up(t.h, bh)
    raw = t.data[t.mip_offsets[0]:]
    lin = deswizzle(raw, wb, hb, bpp, 1 << t.bhlog2)
    if kind == 'rgba8':
        return Image.frombytes('RGBA', (t.w, t.h), lin)
    if kind == 'astc':
        px = t2d.decode_astc(lin, wb * bw, hb * bh, bw, bh)
    else:
        px = getattr(t2d, 'decode_' + kind)(lin, wb * bw, hb * bh)
    im = Image.frombytes('RGBA', (wb * bw, hb * bh), px, 'raw', 'BGRA')
    return im.crop((0, 0, t.w, t.h))


def write_rgba(template, image, name):
    """A BNTX file like `template` (bytes of a one-texture BNTX) holding `image` as RGBA8 sRGB,
    named `name` (as long as the template's texture name: it is replaced in place)."""
    return write(template, image, name, astc_4x4=False)


def write(template, image, name, astc_4x4=True):
    """A BNTX file like `template` (bytes of a one-texture BNTX) holding `image` as ASTC 4x4 sRGB
    (as the game's icons, which gz reads too), or RGBA8 sRGB, named `name` (as long as the
    template's texture name: it is replaced in place)."""
    import struct as st
    d = bytearray(template)
    t = read(bytes(d))[0]
    if len(name) != len(t.name):
        raise ValueError('name %r: must be %d characters, as %r' % (name, len(t.name), t.name))
    w, h = image.size
    # the GPU's block height for the image: the fewest GOBs (8 rows each, up to 16) covering it
    if astc_4x4:
        import astc
        wb, hb, bpp, fmt, pixels = div_up(w, 4), div_up(h, 4), 16, 0x2D06, astc.encode(image)
    else:
        wb, hb, bpp, fmt, pixels = w, h, 4, 0x0B06, image.convert('RGBA').tobytes()
    bhlog2 = 4
    while bhlog2 > 0 and (8 << (bhlog2 - 1)) >= hb:
        bhlog2 -= 1
    data = swizzle(pixels, wb, hb, bpp, 1 << bhlog2)
    data += b'\0' * ((-len(data)) % 0x1000)
    brti, brtd, rlt = t.off, d.find(b'BRTD'), d.find(b'_RLT')
    start = t.mip_offsets[0]
    if start != brtd + 0x10:
        raise ValueError('unexpected layout')
    st.pack_into('<HHHI', d, brti + 0x12, 0, 0, 1, 1)  # tile mode, swizzle, one mip, one sample
    st.pack_into('<IIiiiii', d, brti + 0x1C, fmt, t.access, w, h, 1, 1, bhlog2)
    st.pack_into('<I', d, brti + 0x50, len(data))
    name_off = st.unpack_from('<Q', d, brti + 0x60)[0]
    d[name_off + 2:name_off + 2 + len(name)] = name.encode()
    head, tail = d[:start], bytearray(d[rlt:])
    new_rlt = start + len(data)
    st.pack_into('<I', tail, 4, new_rlt)
    for k in range(st.unpack_from('<I', tail, 8)[0]):  # the relocation table's section for the data
        e = 0x10 + k * 0x18
        if st.unpack_from('<I', tail, e + 8)[0] == brtd:
            st.pack_into('<I', tail, e + 12, 0x10 + len(data))
    st.pack_into('<I', head, brtd + 8, 0x10 + len(data))
    out = head + data + tail
    st.pack_into('<II', out, 0x18, new_rlt, len(out))
    return bytes(out)


if __name__ == '__main__':
    import sys
    for p in sys.argv[1:]:
        for t in read(p):
            print(p.split('/')[-1], t.name, hex(t.format), t.w, t.h, 'mips', t.mips, 'bh', t.bhlog2)
            decode(t).save(t.name + '.png')
