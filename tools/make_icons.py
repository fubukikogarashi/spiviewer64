#!/usr/bin/env python3
"""Generates the catalog icons in res/ (run once; the .ico files can then be edited freely) and
res/icons.rc, which lists them for res/viewer.rc.

    res/folder_<color>.ico       folder ([Display] FolderColor)
    res/folder_<color>_open.ico  the same folder opened (the selected folder in the folder tree)
    res/archive_<color>.ico      archives: ZIP / RAR / LZH, plug-in archives ([Display] ArchiveColor)
    res/spz_<color>.ico          thumbnail caches *.spz ([Display] SpzColor)
    res/file.ico                 files that cannot be opened (.sue / .sue2 when shown)
    res/file_lines.ico           spare design (not used at present): page with text lines
    res/file_x.ico               spare design (not used at present): page with a gray "x" badge
    res/app.ico                  the application icon (design "7b-F Night / blue line": blue folder
                                 holding a night-sky photo and a photo of shapes)

<color>: purple blue teal green amber red kraft graphite navy pink white gray.
Each .ico holds 16 / 20 / 24 / 32 / 40 / 48 / 64 / 96 / 128 / 256 px images (32-bit with alpha);
spiviewer64 picks the size closest to what it needs. Requires Pillow.
Usage: python3 tools/make_icons.py [outdir]
"""
import math
import os
import sys

from PIL import Image, ImageChops, ImageDraw

SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
SS = 4  # drawn at 4x, then reduced (antialiasing)


def rgb(h):
    return ((h >> 16) & 255, (h >> 8) & 255, h & 255)


def lw(S, k=0.035):
    """Outline width: k of the icon size, at least 1 pixel of the final image."""
    return max(int(round(k * S)), SS)


def arc_poly(pts, radii, steps=16):
    """Polygon (unit coordinates) whose corners are rounded with true circular arcs."""
    out, n = [], len(pts)
    for i in range(n):
        p0, p1, p2 = pts[i - 1], pts[i], pts[(i + 1) % n]
        r = radii[i] if isinstance(radii, (list, tuple)) else radii
        if r <= 0:
            out.append(p1)
            continue
        v1 = (p0[0] - p1[0], p0[1] - p1[1])
        v2 = (p2[0] - p1[0], p2[1] - p1[1])
        l1, l2 = math.hypot(*v1), math.hypot(*v2)
        u1 = (v1[0] / l1, v1[1] / l1)
        u2 = (v2[0] / l2, v2[1] / l2)
        ang = math.acos(max(-1.0, min(1.0, u1[0] * u2[0] + u1[1] * u2[1])))
        t = r / math.tan(ang / 2)
        if t > min(l1, l2) * 0.49:
            t = min(l1, l2) * 0.49
            r = t * math.tan(ang / 2)
        bis = (u1[0] + u2[0], u1[1] + u2[1])
        bl = math.hypot(*bis)
        bis = (bis[0] / bl, bis[1] / bl)
        dc = r / math.sin(ang / 2)
        c = (p1[0] + bis[0] * dc, p1[1] + bis[1] * dc)
        a = (p1[0] + u1[0] * t, p1[1] + u1[1] * t)
        b = (p1[0] + u2[0] * t, p1[1] + u2[1] * t)
        a0 = math.atan2(a[1] - c[1], a[0] - c[0])
        da = math.atan2(b[1] - c[1], b[0] - c[0]) - a0
        while da > math.pi:
            da -= 2 * math.pi
        while da < -math.pi:
            da += 2 * math.pi
        for k in range(steps + 1):
            th = a0 + da * k / steps
            out.append((c[0] + r * math.cos(th), c[1] + r * math.sin(th)))
    return out


def poly(d, S, pts, col):
    d.polygon([(x * S, y * S) for x, y in pts], fill=col)


def rr(d, S, box, r, col, outline=None, width=0):
    d.rounded_rectangle([box[0] * S, box[1] * S, box[2] * S, box[3] * S], radius=r * S, fill=col,
                        outline=outline, width=width)


# ---------------------------------------------------------------------------
# Folder (design "3U"): sloped tab, every corner rounded with the same radius R
# ---------------------------------------------------------------------------
R = 0.05


def folder(pal, opened):
    edge, back, front, shine = (rgb(c) for c in pal)

    def draw(d, S):
        w = lw(S)
        g = w / S
        for gg, col in ((g, edge), (0, back)):
            tb = max(0.31, 0.28 + R + 0.01)  # the tab covers the body's top-left rounding
            tab = [(0.07 - gg, 0.20 - gg), (0.36 + gg * 0.4, 0.20 - gg), (0.46 + gg, 0.31), (0.46 + gg, tb), (0.07 - gg, tb)]
            poly(d, S, arc_poly(tab, [R + gg, R * 0.5, 0, 0, 0]), col)
            rr(d, S, (0.07 - gg, 0.28 - gg, 0.93 + gg, 0.84 + gg), R + gg, col)
        if opened:
            flap = [(0.16, 0.44), (0.99, 0.44), (0.92, 0.86), (0.06, 0.86)]
            grown = [(0.16 - g, 0.44 - g), (0.99 + g, 0.44 - g), (0.92 + g, 0.86 + g), (0.06 - g, 0.86 + g)]
            poly(d, S, arc_poly(grown, R + g), edge)
            poly(d, S, arc_poly(flap, R), front)
            rr(d, S, (0.19, 0.455, 0.955, 0.455 + w / S), w / S / 2, shine)
        else:
            rr(d, S, (0.07, 0.36, 0.93, 0.84), R, front)
            rr(d, S, (0.07, 0.36, 0.93, 0.56), R, shine)  # lighter top part
            d.rectangle([0.07 * S, 0.47 * S, 0.93 * S, 0.56 * S], fill=front)
    return draw


# ---------------------------------------------------------------------------
# Archive (box with a zipper; design "G" = kraft)
# ---------------------------------------------------------------------------
def archive(pal=(0x7A5530, 0xB98A57, 0xCFA678, 0x5E4024, 0xF5E9DA)):
    edge, body, lid, zd, zl = (rgb(c) for c in pal)

    def draw(d, S):
        w = lw(S)
        rr(d, S, (0.12, 0.12, 0.88, 0.88), 0.07, body, outline=edge, width=w)
        d.rounded_rectangle([0.12 * S + w, 0.12 * S + w, 0.88 * S - w, 0.30 * S], radius=0.05 * S, fill=lid)
        d.rectangle([0.12 * S + w, 0.24 * S, 0.88 * S - w, 0.30 * S], fill=lid)
        d.rectangle([0.12 * S + w, 0.30 * S - w * 0.3, 0.88 * S - w, 0.30 * S + w * 0.3], fill=edge)
        for k in range(10):  # zipper teeth
            y0 = 0.12 + k * 0.05
            if y0 >= 0.62:
                break
            left, right = (zl, zd) if k % 2 == 0 else (zd, zl)
            top, bottom = max(y0 * S, 0.12 * S + w), min(y0 + 0.05, 0.62) * S
            if bottom <= top:
                continue
            d.rectangle([0.44 * S, top, 0.50 * S, bottom], fill=left)
            d.rectangle([0.50 * S, top, 0.56 * S, bottom], fill=right)
        rr(d, S, (0.41, 0.60, 0.59, 0.76), 0.04, zd)  # pull tab
        rr(d, S, (0.41 + w / S, 0.60 + w / S, 0.59 - w / S, 0.76 - w / S), 0.03, zl)
    return draw


# ---------------------------------------------------------------------------
# Files (rounded page with a folded corner): b' (used), a' and h (spare)
# ---------------------------------------------------------------------------
FE, FP, FF, FL = rgb(0x7A7A7A), rgb(0xEDEDED), rgb(0xC8C8C8), rgb(0xA8A8A8)


def page(d, S, fold=0.20, l=0.20, t=0.08, r=0.80, b=0.92, rad=0.07):
    w = lw(S)
    g = w / S
    outer = [(l - g, t - g), (r - fold, t - g), (r + g, t + fold), (r + g, b + g), (l - g, b + g)]
    inner = [(l, t), (r - fold, t), (r, t + fold), (r, b), (l, b)]
    poly(d, S, arc_poly(outer, [rad + g, 0.02, 0.02, rad + g, rad + g]), FE)
    poly(d, S, arc_poly(inner, [rad, 0.02, 0.02, rad, rad]), FP)
    fold_pts = [(r - fold, t), (r - fold, t + fold), (r, t + fold)]
    poly(d, S, arc_poly([(r - fold - g * 0.5, t), (r - fold - g * 0.5, t + fold + g * 0.5), (r + g * 0.2, t + fold + g * 0.5)],
                        [0, 0.035, 0]), FE)
    poly(d, S, arc_poly(fold_pts, [0, 0.035 - g * 0.5, 0]), FF)


def bars(d, S, ys, x0=0.30, x1=0.70):
    for y in ys:
        d.rounded_rectangle([x0 * S, (y - 0.025) * S, x1 * S, (y + 0.025) * S], radius=0.025 * S, fill=FL)


def file_blank():
    return lambda d, S: page(d, S, fold=0.24)


def file_lines():
    def draw(d, S):
        page(d, S)
        bars(d, S, (0.42, 0.54, 0.66, 0.78))
    return draw


def file_x():
    def draw(d, S):
        page(d, S)
        bars(d, S, (0.42, 0.54, 0.66))
        cx, cy, rad = 0.67, 0.71, 0.18
        d.ellipse([(cx - rad) * S, (cy - rad) * S, (cx + rad) * S, (cy + rad) * S], fill=rgb(0x8A8A8A),
                  outline=rgb(0xF2F2F2), width=lw(S, 0.03))
        k, w = rad * 0.45, lw(S, 0.045)
        d.line([((cx - k) * S, (cy - k) * S), ((cx + k) * S, (cy + k) * S)], fill=(255, 255, 255), width=w)
        d.line([((cx - k) * S, (cy + k) * S), ((cx + k) * S, (cy - k) * S)], fill=(255, 255, 255), width=w)
    return draw


# ---------------------------------------------------------------------------
def render(draw, size):
    S = size * SS
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    draw(ImageDraw.Draw(img), S)
    return img.resize((size, size), Image.LANCZOS)


def save_ico(draw, path):
    imgs = [render(draw, s) for s in SIZES]
    imgs[-1].save(path, format="ICO", sizes=[(s, s) for s in SIZES], append_images=imgs[:-1])
    print("wrote", path)


# ---------------------------------------------------------------------------
# .spz (design "Teal + lines": three stacked cards, the front one with text lines).
# The stack spans the same box as the archive icon (0.12 .. 0.88).
# ---------------------------------------------------------------------------
def spz(pal):
    edge, back2, back1, front, tile = (rgb(c) for c in pal)

    def draw(d, S):
        w = lw(S, 0.03)
        off, n = 0.06, 3
        size = 0.76 - off * (n - 1)
        for k in reversed(range(n)):
            x0, y0 = 0.12 + off * k, 0.12 + off * (n - 1 - k)
            col = (front, back1, back2)[k]
            rr(d, S, (x0, y0, x0 + size, y0 + size), 0.07, col, outline=edge, width=w)
        x0, y0, s = 0.12, 0.12 + off * (n - 1), size
        for k in range(4):  # lines (the last one shorter)
            y = y0 + s * (0.25 + k * 0.17)
            rr(d, S, (x0 + s * 0.18, y - s * 0.035, x0 + s * (0.82 if k < 3 else 0.6), y + s * 0.035), 0.02, tile)
    return draw


def mix(a, b, f):
    a, b = rgb(a), rgb(b)
    return (int(a[0] + (b[0] - a[0]) * f) << 16) | (int(a[1] + (b[1] - a[1]) * f) << 8) | int(a[2] + (b[2] - a[2]) * f)


# Base colors per pattern: edge (dark), body, light, darkest, pale.
# The folder, archive and .spz palettes are derived from them.
COLORS = [
    ("purple",   (0x5B3F99, 0x8E6CC8, 0xA98BDB, 0x4A3380, 0xE9E2F6)),
    ("blue",     (0x2F7DBA, 0x55A6DE, 0x86CBF2, 0x24557F, 0xE3F0FB)),  # the light blue of the folders so far
    ("teal",     (0x1F7F78, 0x34A79D, 0x5CC4BA, 0x175F59, 0xDDF4F1)),
    ("green",    (0x3A7D2C, 0x5BA847, 0x80C46C, 0x2C5F22, 0xE6F4E1)),
    ("amber",    (0xB0700F, 0xE09A2B, 0xF0B957, 0x8A560A, 0xFFF1D9)),
    ("red",      (0x9E2B2B, 0xCC4646, 0xE06C6C, 0x7A2020, 0xFBE3E3)),
    ("kraft",    (0x7A5530, 0xB98A57, 0xCFA678, 0x5E4024, 0xF5E9DA)),
    ("graphite", (0x3E4349, 0x646B73, 0x858C94, 0x2E3237, 0xE4E7EA)),
    ("navy",     (0x1E2E5C, 0x34488A, 0x5367A8, 0x152147, 0xDFE5F5)),
    ("pink",     (0xA8366E, 0xD65A94, 0xE683B0, 0x84295A, 0xFBE3EF)),
    ("white",    (0x8A8A8A, 0xE2E2E2, 0xF2F2F2, 0x6E6E6E, 0xFFFFFF)),  # a very light gray
    ("gray",     (0x6B7076, 0x9A9FA5, 0xB9BDC2, 0x4F5358, 0xF0F1F2)),
]
# The folders use these hand-tuned palettes for these colors (the others use the shared ones above).
FOLDER_PALETTES = {
    "blue":  (0x2F7DBA, 0x55A6DE, 0x86CBF2, 0xB4E2FA),
    "white": (0x868686, 0xCFCFCF, 0xF6F6F6, 0xFFFFFF),
    "gray":  (0x555A60, 0x848A91, 0xA9AFB6, 0xC6CBD1),
}


def folder_pal(base):
    edge, body, light, _, _ = base
    return (edge, body, light, mix(light, 0xFFFFFF, 0.45))


def archive_pal(base):
    edge, body, light, darkest, pale = base
    return (edge, body, light, darkest, pale)


def spz_pal(name, base):
    edge, body, light, _, pale = base
    if name == "white":  # light cards: gray lines
        return (edge, mix(body, edge, 0.25), body, 0xFAFAFA, 0xB4B4B4)
    return (edge, mix(body, edge, 0.4), body, light, pale)


# ---------------------------------------------------------------------------
# Application icon (design "7b-F Night / blue line"): the blue folder (3U, opened) holding two tilted
# photos with a thin blue frame: a night sky (back) and colored shapes (front).
# ---------------------------------------------------------------------------
APP_FOLDER = (0x2F7DBA, 0x55A6DE, 0x86CBF2, 0xB4E2FA)


def vgrad(d, S, box, c0, c1):
    l, t, r, b = box
    y0, y1 = int(t * S), int(b * S)
    for y in range(y0, y1 + 1):
        k = (y - y0) / max(1, y1 - y0)
        d.line([(l * S, y), (r * S, y)], fill=tuple(int(c0[i] + (c1[i] - c0[i]) * k) for i in range(3)))


def scene_night(d, S, box):
    """Night sky with stars, a crescent moon (upper left) and hills."""
    l, t, r, b = box
    w, h = r - l, b - t
    X = lambda x: (l + (1 - x) * w) * S  # mirrored: the moon sits on the left
    Y = lambda y: (t + y * h) * S
    vgrad(d, S, box, (0x1B, 0x2A, 0x5E), (0x3A, 0x55, 0xA0))
    cx, cy, rr_ = 0.70, 0.30, 0.15
    d.ellipse([X(cx + rr_), Y(cy - rr_ * w / h), X(cx - rr_), Y(cy + rr_ * w / h)], fill=(0xFF, 0xE0, 0x7A))
    d.ellipse([X(cx + rr_ * 1.55), Y(cy - rr_ * 1.25 * w / h), X(cx - rr_ * 0.45), Y(cy + rr_ * 0.75 * w / h)],
              fill=(0x24, 0x38, 0x74))
    for x, y, k in ((0.18, 0.22, 0.035), (0.36, 0.14, 0.025), (0.44, 0.38, 0.03), (0.12, 0.48, 0.022)):
        px, py, R_ = X(x), Y(y), w * k * S
        d.polygon([(px, py - R_ * 1.6), (px + R_ * 0.45, py), (px, py + R_ * 1.6), (px - R_ * 0.45, py)], fill=(255, 255, 255))
        d.polygon([(px - R_ * 1.6, py), (px, py - R_ * 0.45), (px + R_ * 1.6, py), (px, py + R_ * 0.45)], fill=(255, 255, 255))
    d.polygon([(X(x), Y(y)) for x, y in ((0, 1), (0, 0.78), (0.30, 0.62), (0.62, 0.80), (1, 0.66), (1, 1))],
              fill=(0x14, 0x22, 0x4C))


def scene_shapes(d, S, box):
    """Red circle, yellow triangle and blue square on cream."""
    l, t, r, b = box
    w, h = r - l, b - t
    P = lambda pts: [((l + x * w) * S, (t + y * h) * S) for x, y in pts]
    d.rectangle([l * S, t * S, r * S, b * S], fill=(0xFF, 0xF6, 0xE5))
    d.ellipse(P([(0.10, 0.18), (0.48, 0.18 + 0.38 * w / h)]), fill=(0xFF, 0x6B, 0x6B))
    d.polygon(P([(0.68, 0.14), (0.92, 0.56), (0.44, 0.56)]), fill=(0xFF, 0xC1, 0x3B))
    d.rounded_rectangle(P([(0.36, 0.58), (0.76, 0.90)]), radius=0.03 * S, fill=(0x2E, 0x9C, 0xDB))


def app_photo(S, box, scene, tilt, visible_bottom, frame=0.015, r=0.03, col=0x2F7DBA):
    """A photo with a thin frame as a layer; the scene fills the part above the folder flap
    (visible_bottom), the hidden rest repeats the scene's bottom color."""
    l, t, rr_, b = box
    lay = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(lay).rounded_rectangle([l * S, t * S, rr_ * S, b * S], radius=r * S, fill=rgb(col))
    l, t, rr_, b = l + frame, t + frame, rr_ - frame, b - frame
    r = max(0.01, r - frame * 0.6)
    sl = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sl)
    vb = min(b, visible_bottom)
    scene(sd, S, (l, t, rr_, vb))
    sd.rectangle([l * S, vb * S, rr_ * S, b * S], fill=sl.getpixel((int((l + rr_) / 2 * S), int(vb * S) - 2)))
    m = Image.new("L", (S, S), 0)
    ImageDraw.Draw(m).rounded_rectangle([l * S, t * S, rr_ * S, b * S], radius=r * S, fill=255)
    sl.putalpha(ImageChops.multiply(sl.getchannel("A"), m))
    lay.alpha_composite(sl)
    return lay.rotate(tilt, center=((box[0] + box[2]) / 2 * S, (box[1] + box[3]) / 2 * S), resample=Image.BICUBIC)


def app_icon_image(size):
    S = size * SS
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    folder(APP_FOLDER, False)(ImageDraw.Draw(img), S)  # back of the folder
    img.alpha_composite(app_photo(S, (0.18, 0.12, 0.62, 0.50), scene_night, 10, 0.44))
    img.alpha_composite(app_photo(S, (0.40, 0.10, 0.84, 0.48), scene_shapes, -8, 0.43))
    flap = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    fd = ImageDraw.Draw(flap)
    edge, _, front, shine = (rgb(c) for c in APP_FOLDER)
    g = lw(S) / S
    poly(fd, S, arc_poly([(0.16 - g, 0.44 - g), (0.99 + g, 0.44 - g), (0.92 + g, 0.86 + g), (0.06 - g, 0.86 + g)], R + g), edge)
    poly(fd, S, arc_poly([(0.16, 0.44), (0.99, 0.44), (0.92, 0.86), (0.06, 0.86)], R), front)
    rr(fd, S, (0.19, 0.455, 0.955, 0.455 + g), g / 2, shine)
    img.alpha_composite(flap)
    return img.resize((size, size), Image.LANCZOS)


def save_app_ico(path):
    imgs = [app_icon_image(s) for s in SIZES]
    imgs[-1].save(path, format="ICO", sizes=[(s, s) for s in SIZES], append_images=imgs[:-1])
    print("wrote", path)


# Resource ids (must match viewer/app.h): folder 200 + i, open folder 220 + i, archive 240 + i,
# .spz 260 + i  (i = index in COLORS, 0 .. 11)
if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "res")
    rc = ["// Generated by tools/make_icons.py: catalog icons (included by viewer.rc)"]
    folders = [(n, FOLDER_PALETTES.get(n) or folder_pal(b)) for n, b in COLORS]
    for i, (name, pal) in enumerate(folders):
        save_ico(folder(pal, False), os.path.join(out, f"folder_{name}.ico"))
        save_ico(folder(pal, True), os.path.join(out, f"folder_{name}_open.ico"))
        rc.append(f'{200 + i} ICON "folder_{name}.ico"')
        rc.append(f'{220 + i} ICON "folder_{name}_open.ico"')
    for i, (name, base) in enumerate(COLORS):
        save_ico(archive(archive_pal(base)), os.path.join(out, f"archive_{name}.ico"))
        save_ico(spz(spz_pal(name, base)), os.path.join(out, f"spz_{name}.ico"))
        rc.append(f'{240 + i} ICON "archive_{name}.ico"')
        rc.append(f'{260 + i} ICON "spz_{name}.ico"')
    save_ico(file_blank(), os.path.join(out, "file.ico"))
    save_ico(file_lines(), os.path.join(out, "file_lines.ico"))
    save_ico(file_x(), os.path.join(out, "file_x.ico"))
    save_app_ico(os.path.join(out, "app.ico"))  # resource 1 in viewer.rc
    rc += ['105 ICON "file.ico"', "// spare designs, not used at present", '110 ICON "file_lines.ico"', '111 ICON "file_x.ico"']
    with open(os.path.join(out, "icons.rc"), "w", newline="\n") as f:
        f.write("\n".join(rc) + "\n")
    print("wrote", os.path.join(out, "icons.rc"))
