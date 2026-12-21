"""A small ASTC 4x4 encoder (LDR), enough for an icon: each block one partition, its RGBA
endpoints (CEM 12, 8 bits each) at the ends of the block's colours along their main axis, and a
4x4 grid of 2-bit weights, as BC1 is (four colours a block, alpha too). Not astcenc's quality, but
no encoder binary is needed, and the game's and gz's decoders read it.

Block (128 bits, little-endian): bits 0-10 the block mode (a 4x4 weight grid, weights 0..3, one
plane), 11-12 the partitions less one (0), 13-16 the endpoint mode (12: RGBA direct), 17-80 the
eight endpoint values (r0 r1 g0 g1 b0 b1 a0 a1, 8 bits each), and the 32 weight bits from bit 127
down (the weight stream bit-reversed).
"""
import numpy as np

# 4x4 grid (mode bits 3:2 = 00: width B+4, height A+2, A = 2, B = 0), weights range 0..3 (R = 100),
# no high precision, one plane
BLOCK_MODE = (0b10 << 5) | (0 << 7) | (0 << 4) | 0b10  # R0 = bit 4 = 0, R2 R1 = bits 1:0 = 1 0
WEIGHTS = np.array([0, 21, 43, 64])  # the 2-bit weights unquantised (of 64)


def _block(px):
    """px: 16 x 4 floats 0..255 -> 16 bytes."""
    mean = px.mean(axis=0)
    d = px - mean
    cov = d.T @ d
    if np.allclose(cov, 0):
        axis = np.array([1.0, 0, 0, 0])
    else:
        w, v = np.linalg.eigh(cov)
        axis = v[:, -1]
    t = d @ axis
    lo, hi = mean + axis * t.min(), mean + axis * t.max()
    e0 = np.clip(np.rint(lo), 0, 255).astype(int)
    e1 = np.clip(np.rint(hi), 0, 255).astype(int)
    # the decoder swaps (blue contraction) when e1's r+g+b < e0's: keep e1's the larger
    if e1[:3].sum() < e0[:3].sum():
        e0, e1 = e1, e0
    # each texel's weight: the nearest of the four colours
    cols = (e0[None, :] * (64 - WEIGHTS[:, None]) + e1[None, :] * WEIGHTS[:, None] + 32) / 64.0
    wi = np.argmin(((px[:, None, :] - cols[None, :, :]) ** 2).sum(axis=2), axis=1)
    bits = BLOCK_MODE | (0 << 11) | (12 << 13)
    vals = [e0[0], e1[0], e0[1], e1[1], e0[2], e1[2], e0[3], e1[3]]
    for i, v in enumerate(vals):
        bits |= int(v) << (17 + 8 * i)
    for i, wv in enumerate(wi):  # weight i's 2 bits, LSB first, from bit 127 down
        for b in range(2):
            if (int(wv) >> b) & 1:
                bits |= 1 << (127 - (2 * i + b))
    return bits.to_bytes(16, 'little')


def encode(image):
    """An RGBA PIL image -> ASTC 4x4 blocks, row by row (linear, not swizzled)."""
    a = np.asarray(image.convert('RGBA'), dtype=np.float64)
    h, w = a.shape[:2]
    hb, wb = -(-h // 4), -(-w // 4)
    pad = np.zeros((hb * 4, wb * 4, 4))
    pad[:h, :w] = a
    pad[h:, :w] = a[h - 1:h]  # edge texels repeated into the padding
    pad[:, w:] = pad[:, w - 1:w]
    out = bytearray()
    for by in range(hb):
        for bx in range(wb):
            out += _block(pad[by * 4:by * 4 + 4, bx * 4:bx * 4 + 4].reshape(16, 4))
    return bytes(out)
