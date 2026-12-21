"""Shapes from the game's bfres models (v10): positions, normals, uvs, triangle indices.

A shape (FSHP) points at its vertex buffer (FVTX: attributes {name, format, offset}, one buffer
with a stride) and its mesh (index buffer offset, primitive, index format, count). The buffers'
data is in one section of the file, at the offset the header gives."""
import struct
import numpy as np

ATTR_FORMATS = {
    0x1805: ('f4', 3), 0x1205: ('f2', 2), 0x1105: ('f4', 2), 0x0E02: ('1010102', 4),
    0x0B01: ('u1n', 4), 0x0B03: ('u1', 4), 0x0B02: ('i1n', 4), 0x1201: ('u2n', 2), 0x1202: ('i2n', 2),
    0x0201: ('u1n', 1), 0x0203: ('u1', 1), 0x0901: ('u1n', 2), 0x0903: ('u1', 2),
}


class Shape:
    pass


def _str(d, o):
    n = struct.unpack_from('<H', d, o)[0]
    return d[o + 2:o + 2 + n].decode()


def _q(d, o):
    return struct.unpack_from('<Q', d, o)[0]


def _attr(d, base, stride, count, fmt, off):
    kind, n = ATTR_FORMATS[fmt]
    raw = np.frombuffer(d, np.uint8, count * stride, base).reshape(count, stride)[:, off:]
    if kind == 'f4':
        return raw[:, :4 * n].copy().view('<f4').reshape(count, n)
    if kind == 'f2':
        return raw[:, :2 * n].copy().view('<f2').astype(np.float32).reshape(count, n)
    if kind == '1010102':
        v = raw[:, :4].copy().view('<u4').ravel()
        out = []
        for sh in (0, 10, 20):
            c = ((v >> sh) & 0x3FF).astype(np.int32)
            c = np.where(c >= 512, c - 1024, c)
            out.append(np.maximum(c / 511.0, -1.0))
        return np.stack(out, 1).astype(np.float32)
    if kind == 'u1n':
        return raw[:, :n].astype(np.float32) / 255.0
    if kind == 'u1':
        return raw[:, :n].astype(np.int32)
    if kind == 'u2n':
        return raw[:, :2 * n].copy().view('<u2').astype(np.float32).reshape(count, n) / 65535.0
    if kind == 'i2n':
        return np.maximum(raw[:, :2 * n].copy().view('<i2').astype(np.float32).reshape(count, n) / 32767.0, -1.0)
    raise ValueError(hex(fmt))


def load(path_or_data):
    """The model's shapes by name (path or bytes)."""
    d = path_or_data if isinstance(path_or_data, (bytes, bytearray)) else open(path_or_data, 'rb').read()
    shapes = {}
    sec = _buffer_section(d)
    j = d.find(b'FSHP')
    while j >= 0:
        s = Shape()
        s.name = _str(d, _q(d, j + 8))
        fv = _q(d, j + 0x10)
        mesh = _q(d, j + 0x18)
        n_attr = d[fv + 0x4C]
        count = struct.unpack_from('<I', d, fv + 0x50)[0]
        vb_off = struct.unpack_from('<I', d, fv + 0x48)[0]
        stride = struct.unpack_from('<I', d, _q(d, fv + 0x38))[0]
        attrs = {}
        for k in range(n_attr):
            e = _q(d, fv + 8) + k * 16
            nm = _str(d, _q(d, e))
            fmt, off, buf = struct.unpack_from('<HxxHH', d, e + 8)
            if fmt in ATTR_FORMATS and buf == 0:
                try:
                    attrs[nm] = _attr(d, sec + vb_off, stride, count, fmt, off)
                except ValueError:
                    pass
        ib_off, prim, ifmt, icount, first = struct.unpack_from('<IIIII', d, mesh + 0x20)
        dt = '<u2' if ifmt == 1 else '<u4'
        idx = np.frombuffer(d, dt, icount, sec + ib_off).astype(np.int64) + first
        s.attrs = attrs
        s.tris = idx.reshape(-1, 3)
        shapes[s.name] = s
        j = d.find(b'FSHP', j + 4)
    return shapes


def _buffer_section(d):
    # the vertex and index data: {u32 ?, u32 size, u64 offset} in the header (+0x168 in the models
    # seen), page aligned
    for o in range(0x100, 0x400, 8):
        size = struct.unpack_from('<I', d, o + 4)[0]
        off = struct.unpack_from('<Q', d, o + 8)[0]
        if 0 < off < len(d) and size > 0x1000 and off + size <= len(d) and (off + size) % 0x1000 == 0 \
                and off % 0x1000 == 0 and struct.unpack_from('<I', d, o)[0] in (0x24, 0x20, 0x21, 0x25):
            return off
    raise ValueError('no buffer section')


if __name__ == '__main__':
    import sys
    for nm, s in load(sys.argv[1]).items():
        p = s.attrs.get('_p0')
        print(nm, len(p), len(s.tris), p.min(0).round(3), p.max(0).round(3), list(s.attrs))
