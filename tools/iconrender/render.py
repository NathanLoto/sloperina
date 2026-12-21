"""Render one boot of a bfres model side-on, as the game's item icons are, to an RGBA image."""
import numpy as np
from PIL import Image

import bntx
import mesh


def load_tex(path_or_data):
    return np.asarray(bntx.decode(bntx.read(path_or_data)[0]).convert('RGBA'), np.float32) / 255.0


def srgb_to_lin(c):
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def lin_to_srgb(c):
    c = np.clip(c, 0, 1)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * c ** (1 / 2.4) - 0.055)


def sample(tex, uv):
    h, w = tex.shape[:2]
    x = (uv[..., 0] % 1.0) * w - 0.5
    y = (uv[..., 1] % 1.0) * h - 0.5
    x0 = np.floor(x).astype(int)
    y0 = np.floor(y).astype(int)
    fx = (x - x0)[..., None]
    fy = (y - y0)[..., None]
    x0 %= w
    y0 %= h
    x1 = (x0 + 1) % w
    y1 = (y0 + 1) % h
    return ((tex[y0, x0] * (1 - fx) + tex[y0, x1] * fx) * (1 - fy)
            + (tex[y1, x0] * (1 - fx) + tex[y1, x1] * fx) * fy)


def render(parts, size=341, ss=4, side=1, yaw=0.0, pitch=0.0, margin=0.09, light=(-0.5, 0.6, 0.6),
           ambient=0.35, foot=1, scale_fit=True, view_bbox=None):
    """parts: [(shape, albedo, ao or None, alpha cutoff or None)]. side: which way the toes point."""
    big = size * ss
    tris_all = []
    for shape, alb, ao, cut in parts:
        p = shape.attrs['_p0'].astype(np.float64)
        keep = (p[:, 0] * foot) > 0
        tri = shape.tris[keep[shape.tris].all(1)]
        tris_all.append((shape, alb, ao, cut, tri))
    # view: looking along -x (foot's outer side for the left foot), screen x = -z * side, y down = -y
    cy, sy = np.cos(yaw), np.sin(yaw)
    cp, sp = np.cos(pitch), np.sin(pitch)
    rot_yaw = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    rot_pitch = np.array([[1, 0, 0], [0, cp, -sp], [0, sp, cp]])
    R = rot_pitch @ rot_yaw

    def view(p):
        q = p @ R.T
        return np.stack([-q[:, 2] * side, -q[:, 1], q[:, 0]], 1)  # screen x, screen y, depth (bigger: nearer)

    pts = np.concatenate([view(s.attrs['_p0'][np.unique(t)]) for s, _, _, _, t in tris_all])
    lo, hi = (pts[:, :2].min(0), pts[:, :2].max(0)) if view_bbox is None else view_bbox
    span = (hi - lo).max()
    scale = big * (1 - 2 * margin) / span
    off = (big - (hi - lo) * scale) / 2 - lo * scale

    colour = np.zeros((big, big, 3))
    alpha = np.zeros((big, big))
    zbuf = np.full((big, big), -1e9)
    L = np.array(light, float)
    L /= np.linalg.norm(L)
    Lv = L  # light in view space: x right, y up, z towards camera
    for shape, alb, ao, cut, tri in tris_all:
        P = view(shape.attrs['_p0'].astype(np.float64))
        S = P[:, :2] * scale + off
        N = shape.attrs['_n0'][:, :3].astype(np.float64) @ R.T
        N = np.stack([-N[:, 2] * side, N[:, 1], N[:, 0]], 1)  # x right, y up, z to camera
        UV = shape.attrs['_u0'].astype(np.float64)
        for a, b, c in tri:
            xs = S[[a, b, c], 0]
            ys = S[[a, b, c], 1]
            x0, x1 = int(max(np.floor(xs.min()), 0)), int(min(np.ceil(xs.max()), big - 1))
            y0, y1 = int(max(np.floor(ys.min()), 0)), int(min(np.ceil(ys.max()), big - 1))
            if x1 < x0 or y1 < y0:
                continue
            den = (ys[1] - ys[2]) * (xs[0] - xs[2]) + (xs[2] - xs[1]) * (ys[0] - ys[2])
            if abs(den) < 1e-12:
                continue
            gx, gy = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
            w0 = ((ys[1] - ys[2]) * (gx - xs[2]) + (xs[2] - xs[1]) * (gy - ys[2])) / den
            w1 = ((ys[2] - ys[0]) * (gx - xs[2]) + (xs[0] - xs[2]) * (gy - ys[2])) / den
            w2 = 1 - w0 - w1
            inside = (w0 >= 0) & (w1 >= 0) & (w2 >= 0)
            if not inside.any():
                continue
            z = w0 * P[a, 2] + w1 * P[b, 2] + w2 * P[c, 2]
            zb = zbuf[y0:y1 + 1, x0:x1 + 1]
            vis = inside & (z > zb)
            if not vis.any():
                continue
            w = np.stack([w0[vis], w1[vis], w2[vis]], 1)
            uv = w @ UV[[a, b, c]]
            t = sample(alb, uv)
            if cut is not None and t[:, 3].max() <= cut:
                continue
            opaque = t[:, 3] > cut if cut is not None else np.ones(len(t), bool)
            n = w @ N[[a, b, c]]
            n /= np.linalg.norm(n, axis=1, keepdims=True) + 1e-9
            # faces seen from behind: flip their normals
            n = np.where((n[:, 2:3] < 0), -n, n)
            lam = np.clip(n @ Lv, 0, 1)
            h = Lv + np.array([0, 0, 1.0])
            h /= np.linalg.norm(h)
            spec = np.clip(n @ h, 0, 1) ** 24 * 0.18
            base = srgb_to_lin(t[:, :3])
            occ = sample(ao, uv)[:, 0:1] if ao is not None else 1.0
            rim = (1 - np.clip(n[:, 2], 0, 1)) ** 3 * 0.12
            lit = base * (ambient + (1 - ambient) * lam[:, None]) * occ + spec[:, None] + rim[:, None] * base
            sel = np.zeros_like(vis)
            sel[vis] = opaque
            if not sel.any():
                continue
            cb = colour[y0:y1 + 1, x0:x1 + 1]
            cb[sel] = lit[opaque]
            alpha[y0:y1 + 1, x0:x1 + 1][sel] = 1.0
            zb[sel] = z[sel]
    rgb = lin_to_srgb(colour)
    img = np.concatenate([rgb, alpha[..., None]], 2)
    im = Image.fromarray((img * 255 + 0.5).astype(np.uint8), 'RGBA')
    # premultiplied downsample, so edges don't pick up the black background
    pm = np.asarray(im, np.float32) / 255.0
    pm[..., :3] *= pm[..., 3:4]
    pm = pm.reshape(size, ss, size, ss, 4).mean((1, 3))
    a = pm[..., 3:4]
    pm[..., :3] = np.where(a > 0, pm[..., :3] / np.maximum(a, 1e-6), 0)
    return Image.fromarray((pm * 255 + 0.5).astype(np.uint8), 'RGBA')


def shadow(icon, size=205, blur=6):
    """The _Sh texture: the icon's silhouette, blurred, black."""
    from PIL import ImageFilter
    a = icon.getchannel('A').resize((size, size), Image.LANCZOS).filter(ImageFilter.GaussianBlur(blur))
    out = Image.new('RGBA', (size, size), (0, 0, 0, 0))
    out.putalpha(a)
    return out
