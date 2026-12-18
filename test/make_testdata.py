#!/usr/bin/env python3
"""Re-creates test/data (the files test/harness.cpp and the manual checks in TESTING.txt use).

    python3 test/make_testdata.py            # -> test/data next to this script
    python3 test/make_testdata.py OUTDIR     # -> another folder

Needs:
  - Python 3 with Pillow                    (pip install pillow)
  - zig, as for build.sh                    (pip install ziglang)  the 32-bit test plug-ins (.spi)
  - rar  (RARLAB, optional)                 RAR5 archives; without it the prebuilt ones in
                                            test/fixtures are copied (their checks do not depend
                                            on the other files)
  - lha  (jLHA "jlha-utils" or LHa for UNIX) -lh0- / -lh5- / -lh6- / -lh7- archives with header
                                            levels 0 / 1 / 2; without it they are skipped (the
                                            harness section [11] and parts of [16] / [17] fail)

The images are drawn here; their bytes may differ between Pillow versions, but every check only
uses sizes, colours and names (and the LZH check compares the archives with data/lzsrc, which is
written in the same run). Existing files in OUTDIR are replaced; nothing else is deleted.

Then the harness (built as described in TESTING.txt) runs as
    wine test/harness.exe 'Z:\\path\\to\\test\\data'
"""
import colorsys
import os
import random
import shutil
import struct
import subprocess
import sys
import time
import zipfile
import zlib

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is needed: pip install pillow")

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(HERE, "data")
FIXTURES = os.path.join(HERE, "fixtures")
warnings = []


def path(*p):
    full = os.path.join(OUT, *p)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    return full


def write(rel, data):
    with open(path(rel), "wb") as f:
        f.write(data)


def stamp(rel, y, mo, d, h=10, mi=0):
    t = time.mktime((y, mo, d, h, mi, 0, 0, 0, -1))
    os.utime(path(rel), (t, t))


def jpeg(im, q=80):
    import io
    b = io.BytesIO()
    im.convert("RGB").save(b, "JPEG", quality=q)
    return b.getvalue()


def png(im):
    import io
    b = io.BytesIO()
    im.save(b, "PNG")
    return b.getvalue()


def bmp(im):
    import io
    b = io.BytesIO()
    im.convert("RGB").save(b, "BMP")
    return b.getvalue()


def flat(w, h, rgb):
    return Image.new("RGB", (w, h), rgb)


def tst(w, h):
    """Image format of the test plug-in: "TSTIMG" u32 w u32 h + RGB (top-down);
    pixel = (x*255/(w-1), y*255/(h-1), 128)"""
    px = bytearray()
    for y in range(h):
        g = y * 255 // (h - 1)
        for x in range(w):
            px += bytes((x * 255 // (w - 1), g, 128))
    return b"TSTIMG" + struct.pack("<II", w, h) + bytes(px)


def tarc(entries):
    """Archive format of the test plug-in: "TSTARC" u32 n + n * {char name[64] (ANSI); u32 off; u32 size} + data"""
    head = b"TSTARC" + struct.pack("<I", len(entries))
    off = len(head) + 72 * len(entries)
    table, body = b"", b""
    for name, data in entries:
        table += name.encode("cp932").ljust(64, b"\0") + struct.pack("<II", off + len(body), len(data))
        body += data
    return head + table + body


def stored_zip_cp932(entries, date=(2024, 3, 15, 10, 30, 0)):
    """ZIP with Shift_JIS names and without the UTF-8 flag (Python's zipfile always sets it), stored."""
    dt = ((date[3] << 11) | (date[4] << 5) | (date[5] // 2), ((date[0] - 1980) << 9) | (date[1] << 5) | date[2])
    local, central = b"", b""
    for name, data in entries:
        n = name.encode("cp932")
        crc = zlib.crc32(data) & 0xFFFFFFFF
        off = len(local)
        local += struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, dt[0], dt[1], crc, len(data), len(data), len(n), 0) + n + data
        central += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, 0, 0, dt[0], dt[1], crc, len(data), len(data),
                               len(n), 0, 0, 0, 0, 0, off) + n
    end = struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(central), len(local), 0)
    return local + central + end


def hue_color(i, n=150):
    r, g, b = colorsys.hsv_to_rgb(i / n, 0.70, 0.894)
    return (round(r * 255), round(g * 255), round(b * 255))


def framed(i):
    """4000x4000, a colour of the hue circle with a white frame (the 150 images of 'many')"""
    im = flat(4000, 4000, hue_color(i))
    ImageDraw.Draw(im).rectangle([400, 400, 3600, 3600], outline=(255, 255, 255), width=60)
    return im


def tool(name):
    return shutil.which(name)


def run(cmd, cwd=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise RuntimeError("failed: %s\n%s" % (" ".join(cmd), r.stdout.decode(errors="replace")))


# ---------------------------------------------------------------------------------------------
def make_pics():
    print("pics/")
    im = Image.new("RGBA", (4000, 4000), (30, 120, 200, 255))
    d = ImageDraw.Draw(im)
    d.rectangle([0, 0, 3999, 499], fill=(255, 0, 0, 0))  # transparent band at the top
    d.ellipse([1000, 1000, 3000, 3000], fill=(250, 200, 0, 255))
    write("pics/photo_01.png", png(im))
    two = flat(4000, 3000, (200, 30, 30))
    ImageDraw.Draw(two).rectangle([2000, 0, 3999, 2999], fill=(10, 180, 90))
    write("pics/photo_02.jpg", jpeg(two))
    write("pics/日本語の名前_10.jpg", jpeg(two))
    write("pics/plugin_img_3.tst", tst(300, 200))
    write("pics/crash.tst", tst(10, 10))  # "crash" in the name: the test plug-in crashes on it
    write("pics/ユニコードé€😀.tst", tst(50, 40))  # not representable in Shift_JIS
    write("pics/memo.sue", b"memo")  # files of unknown types ([Display] OtherFiles)
    write("pics/memo.sue2", b"memo2")
    os.makedirs(os.path.join(OUT, "pics", "subfolder"), exist_ok=True)
    comic = tarc([
        ("book\\page10.png", png(flat(800, 600, (255, 0, 0)))),
        ("book\\page2.jpg", jpeg(flat(640, 480, (0, 255, 0)))),
        ("book\\page1.tst", tst(120, 90)),
        ("readme.txt", b"hello"),
        ("book\\ページ3.png", png(flat(800, 600, (0, 0, 255)))),
    ])
    write("pics/comic.tarc", comic)
    # an (empty) thumbnail cache of the archive: listed in the folder, _thumbnail.spz never
    write("pics/comic.tarc.spz", b"SPZ1" + struct.pack("<IIII", 1, 80, 0x00FFFFFF, 0))
    # times for the sort checks: plugin_img_3.tst oldest ... comic.tarc newest
    for rel, day, hour in [("plugin_img_3.tst", 1, 10), ("crash.tst", 2, 10), ("memo.sue", 2, 12), ("memo.sue2", 2, 12),
                           ("photo_01.png", 3, 10), ("日本語の名前_10.jpg", 4, 10), ("photo_02.jpg", 5, 10),
                           ("ユニコードé€😀.tst", 6, 10), ("comic.tarc", 7, 0)]:
        stamp("pics/" + rel, 2024, 1, day, hour)
    return comic


def make_many():
    print("many/ (150 images 4000x4000, takes a while)")
    for i in range(150):
        write("many/img_%d.jpg" % i, jpeg(framed(i)))


def make_folders():
    print("fold/ skip/ gridtest/")
    shutil.copyfile(path("many/img_1.jpg"), path("fold/a.jpg"))
    for sub in ("アルバム", "写真", "資料"):
        os.makedirs(os.path.join(OUT, "fold", sub), exist_ok=True)
    rnd = random.Random(7)
    shutil.copyfile(path("many/img_1.jpg"), path("skip/a.jpg"))
    write("skip/b.jpg", bytes(rnd.getrandbits(8) for _ in range(3000)))  # broken (not an image)
    write("skip/bad.jpg", bytes(rnd.getrandbits(8) for _ in range(5000)))  # broken (not an image)
    shutil.copyfile(path("many/img_3.jpg"), path("skip/c.jpg"))
    write("skip/empty.png", b"")  # 0 bytes
    # 3000x3000 grid with coordinates every 100 px (scrolling / zoom checks)
    g = flat(3000, 3000, (20, 20, 20))
    d = ImageDraw.Draw(g)
    for k in range(0, 3001, 100):
        d.rectangle([0, k - 1, 2999, k + 2], fill=(255, 120, 0))
    for k in range(0, 3001, 100):
        d.rectangle([k - 1, 0, k + 2, 2999], fill=(0, 200, 255))
    try:
        font = ImageFont.load_default(size=11)
    except TypeError:
        font = ImageFont.load_default()
    for y in range(0, 3000, 100):
        for x in range(0, 3000, 100):
            d.text((x + 5, y + 5), "%d,%d" % (x, y), fill=(237, 237, 237), font=font)
    write("gridtest/grid.png", png(g))


def make_arcs():
    print("arcs/")
    book = [("01.jpg", jpeg(flat(800, 600, (255, 0, 0)))), ("02.png", png(flat(800, 600, (0, 255, 0)))),
            ("10.jpg", jpeg(flat(800, 600, (0, 0, 255)))), ("sub/03.jpg", jpeg(flat(800, 600, (255, 255, 0)))),
            ("日本語_04.png", png(flat(800, 600, (255, 0, 255)))), ("readme.txt", b"hello")]
    with zipfile.ZipFile(path("arcs/book.zip"), "w", zipfile.ZIP_DEFLATED) as z:
        for n, data in book:
            z.writestr(n, data)
    write("arcs/sjis.zip", stored_zip_cp932([("ページ1.jpg", jpeg(flat(800, 600, (0, 255, 255)))),
                                             ("ページ2.jpg", jpeg(flat(800, 600, (128, 128, 128))))]))
    rar = tool("rar")
    rars = ("book5.rar", "locked.rar", "solid40.rar")
    if rar:
        src = os.path.dirname(path("arcs/_rarsrc/x"))
        shutil.rmtree(src, ignore_errors=True)
        for n, data in book:
            os.makedirs(os.path.dirname(os.path.join(src, "book", n)), exist_ok=True)
            with open(os.path.join(src, "book", n), "wb") as f:
                f.write(data)
        for r in rars:
            if os.path.exists(path("arcs", r)):
                os.remove(path("arcs", r))
        run([rar, "a", "-ma5", "-r", "-idq", path("arcs/book5.rar"), "*"], cwd=os.path.join(src, "book"))
        run([rar, "a", "-ma5", "-psecret", "-idq", path("arcs/locked.rar"), "01.jpg"], cwd=os.path.join(src, "book"))
        many = [os.path.join(OUT, "many", "img_%d.jpg" % i) for i in range(40)]
        run([rar, "a", "-ma5", "-s", "-ep", "-idq", path("arcs/solid40.rar")] + many)
        shutil.rmtree(src, ignore_errors=True)
    else:
        for r in rars:
            shutil.copyfile(os.path.join(FIXTURES, r), path("arcs", r))
        warnings.append("rar not found: arcs/*.rar copied from test/fixtures")


def make_lzh():
    print("lzsrc/ and arcs/t_lh*.lzh")
    rnd = random.Random(1)
    im = flat(1200, 900, (30, 60, 90))
    d = ImageDraw.Draw(im)
    for _ in range(160):  # random rectangles: something to compress
        x, y = rnd.randrange(1200), rnd.randrange(900)
        w, h = rnd.randrange(8, 90), rnd.randrange(4, 60)
        d.rectangle([x, y, x + w, y + h], fill=(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)))
    src = {"p01.jpg": jpeg(im), "p02.png": png(im), "dir/p03.bmp": bmp(im), "p10.jpg": jpeg(flat(640, 480, (200, 40, 40)))}
    src["日本語05.jpg"] = src["p01.jpg"]
    for n, data in src.items():
        write("lzsrc/" + n, data)
    lha = tool("lha")
    if not lha:
        warnings.append("lha not found: arcs/t_lh*.lzh not made (jlha-utils or LHa for UNIX)")
        return
    order = ["dir/p03.bmp", "p01.jpg", "p02.png", "p10.jpg", "日本語05.jpg"]
    env = dict(os.environ, LANG="C.UTF-8", LC_ALL="C.UTF-8")
    jobs = [("t_lh%d_lv%d.lzh" % (m, lv), "a%do%dy" % (lv, m)) for m in (5, 6, 7) for lv in (0, 1, 2)]
    jobs.append(("t_lh0_lv2.lzh", "az2y"))  # -lh0- (stored)
    for name, opts in jobs:
        out = path("arcs", name)
        if os.path.exists(out):
            os.remove(out)
        run([lha, opts, out] + order, cwd=os.path.join(OUT, "lzsrc"), env=env)
        data = open(out, "rb").read()
        if b"\x93\xfa\x96{\x8c\xea05.jpg" not in data:  # 日本語05.jpg in Shift_JIS
            warnings.append("%s: the Japanese name is not stored in Shift_JIS (option 'y' of jLHA)" % name)


def make_plugins(comic):
    print("plugins*/ (32-bit test plug-ins from test/testspi.cpp)")
    write("plugins_img/fake.png", tst(300, 200))  # plug-in formats named like real ones
    write("plugins_img/fake.lzh", comic)
    write("plugins_zip/fake.zip", comic)
    write("plugins_zip/fake.rar", comic)
    zig = [sys.executable, "-m", "ziglang"]
    try:
        run(zig + ["version"])
    except Exception:
        warnings.append("zig not found (pip install ziglang): the .spi plug-ins were not built")
        return
    builds = [("plugins/timg.spi", ["-DIMAGE"], "img.def"), ("plugins/tarc.spi", [], "arc.def"),
              ("plugins_img/tpng.spi", ["-DIMAGE", '-DIMG_PATTERN="*.tst;*.png;*.jpg"'], "img.def"),
              ("plugins_img/tlzh.spi", ['-DARC_PATTERN="*.lzh;*.tarc"'], "arc.def"),
              ("plugins_zip/timg.spi", ["-DIMAGE"], "img.def"),
              ("plugins_zip/tzip.spi", ['-DARC_PATTERN="*.zip;*.rar;*.tarc"'], "arc.def")]
    for rel, defs, deffile in builds:
        out = path(rel)
        run(zig + ["c++", "-target", "x86-windows-gnu", "-shared", "-O2"] + defs +
            [os.path.join(HERE, "testspi.cpp"), os.path.join(HERE, deffile), "-o", out])
        for extra in (".pdb", ".lib"):
            p = os.path.splitext(out)[0] + extra
            if os.path.exists(p):
                os.remove(p)
        lib = os.path.join(os.path.dirname(out), "testspi.lib")
        if os.path.exists(lib):
            os.remove(lib)


def make_gif():
    """gif/: animated GIFs (harness [22], manual checks of the image window) and a still one."""
    def numbered(n, size, cols):
        out = []
        for i in range(n):
            im = Image.new("RGB", size, cols[i % len(cols)])
            ImageDraw.Draw(im).text((5, 5), str(i), fill=(0, 0, 0))
            out.append(im)
        return out
    cols = [(255, 0, 0), (0, 200, 0), (0, 0, 255), (255, 200, 0)]
    f = numbered(4, (120, 80), cols)
    f[0].save(path("gif", "anim_loop.gif"), save_all=True, append_images=f[1:], duration=200, loop=0)   # forever
    f = numbered(3, (120, 80), cols)
    f[0].save(path("gif", "anim_once.gif"), save_all=True, append_images=f[1:], duration=300)           # no loop block
    f = numbered(3, (120, 80), cols)
    f[0].save(path("gif", "anim_twice.gif"), save_all=True, append_images=f[1:], duration=300, loop=1)  # played twice
    # a square moving on a transparent background, disposal 2 (the frames are partial rectangles)
    fr = []
    for i in range(6):
        im = Image.new("P", (100, 60), 0)
        im.putpalette([0, 0, 0, 255, 0, 255, 0, 255, 255] + [0] * 759)
        ImageDraw.Draw(im).rectangle([i * 15, 20, i * 15 + 14, 34], fill=1)
        fr.append(im)
    fr[0].save(path("gif", "anim_dispose2.gif"), save_all=True, append_images=fr[1:], duration=150, loop=0,
               transparency=0, disposal=2, optimize=False)
    # overlays taken back with disposal 3 (restore to previous)
    base = Image.new("RGB", (80, 80), (40, 40, 160))
    fr = [base]
    for i in range(1, 5):
        im = base.copy()
        ImageDraw.Draw(im).ellipse([i * 12, 30, i * 12 + 18, 48], fill=(250, 250, 0))
        fr.append(im)
    fr[0].save(path("gif", "anim_dispose3.gif"), save_all=True, append_images=fr[1:], duration=150, loop=0,
               disposal=[1, 3, 3, 3, 3])
    s = Image.new("RGB", (40, 30), (255, 255, 255))
    d = ImageDraw.Draw(s)
    d.rectangle([5, 5, 20, 20], fill=(255, 0, 0))
    d.line([0, 29, 39, 0], fill=(0, 0, 255))
    s.save(path("gif", "still.gif"))
    with zipfile.ZipFile(path("gif", "anims.zip"), "w") as z:
        z.write(path("gif", "anim_loop.gif"), "anim_loop.gif")
        z.write(path("gif", "still.gif"), "still.gif")


def make_cursor():
    """cursor/: cursors (.cur) and animated cursors (.ani) (harness [23])."""
    import io

    def ico_bytes(imgs, fmt):  # fmt: "bmp" (32-bit DIB with AND mask) or "png"
        b = io.BytesIO()
        imgs[0].save(b, format="ICO", sizes=[i.size for i in imgs], append_images=imgs[1:], bitmap_format=fmt)
        return b.getvalue()

    def to_cur(ico, hot=(3, 4)):  # icon -> cursor: type 2, hotspot in the planes / bit count fields
        d = bytearray(ico)
        d[2:4] = struct.pack("<H", 2)
        for i in range(struct.unpack_from("<H", d, 4)[0]):
            struct.pack_into("<HH", d, 6 + i * 16 + 4, hot[0], hot[1])
        return bytes(d)

    def pie(size, col):
        im = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        ImageDraw.Draw(im).pieslice([2, 2, size - 3, size - 3], 0, 270, fill=col)
        return im

    write("cursor/arrow_bmp.cur", to_cur(ico_bytes([pie(32, (255, 0, 0, 255))], "bmp")))
    write("cursor/arrow_png.cur", to_cur(ico_bytes([pie(48, (0, 128, 255, 255))], "png")))
    b = io.BytesIO()  # three sizes (16 red / 32 blue / 48 green): the largest is shown
    pie(48, (0, 200, 0, 255)).save(b, format="ICO", sizes=[(16, 16), (48, 48), (32, 32)],
                                   append_images=[pie(16, (255, 0, 0, 255)), pie(32, (0, 0, 255, 255))], bitmap_format="bmp")
    write("cursor/multi.cur", to_cur(b.getvalue()))
    write("cursor/multi.ico", b.getvalue())  # the same as an icon
    # 1-bit cursor: left half white, right half transparent (AND mask)
    hdr = struct.pack("<IiiHHIIiiII", 40, 32, 64, 1, 1, 0, 0, 0, 0, 2, 0)
    bits = hdr + bytes([0, 0, 0, 0, 255, 255, 255, 0]) + b"\xff\xff\x00\x00" * 32 + b"\x00\x00\xff\xff" * 32
    write("cursor/mono.cur", struct.pack("<HHH", 0, 2, 1) + struct.pack("<BBBBHHII", 32, 32, 2, 0, 1, 1, len(bits), 22) + bits)

    def ani(frames, rate=None, seq=None, jif=10):
        fr = b"".join(b"icon" + struct.pack("<I", len(f)) + f + (b"\0" if len(f) % 2 else b"") for f in frames)
        lst = b"LIST" + struct.pack("<I", 4 + len(fr)) + b"fram" + fr
        nsteps = len(seq) if seq else len(frames)
        anih = struct.pack("<9I", 36, len(frames), nsteps, 0, 0, 0, 0, jif, 1 | (2 if seq else 0))
        body = b"ACON" + b"anih" + struct.pack("<I", 36) + anih
        if rate:
            body += b"rate" + struct.pack("<I", 4 * len(rate)) + struct.pack("<%dI" % len(rate), *rate)
        if seq:
            body += b"seq " + struct.pack("<I", 4 * len(seq)) + struct.pack("<%dI" % len(seq), *seq)
        return b"RIFF" + struct.pack("<I", len(body + lst)) + body + lst

    cols = [(255, 0, 0, 255), (0, 200, 0, 255), (0, 0, 255, 255), (255, 200, 0, 255)]
    fs = [to_cur(ico_bytes([Image.new("RGBA", (32, 32), c)], "bmp")) for c in cols]
    write("cursor/spin.ani", ani(fs, jif=12))                                     # 4 frames, 200 ms each
    write("cursor/seq.ani", ani(fs[:3], rate=[6, 12, 30, 12], seq=[2, 0, 1, 0]))  # blue / red / green / red
    write("cursor/png.ani", ani([ico_bytes([Image.new("RGBA", (48, 48), c)], "png") for c in cols[:2]], jif=15))
    write("cursor/broken.ani", b"RIFF\x10\0\0\0ACONanih\x04\0\0\0abcd")
    with zipfile.ZipFile(path("cursor", "cursors.zip"), "w") as z:
        z.write(path("cursor", "spin.ani"), "spin.ani")
        z.write(path("cursor", "arrow_bmp.cur"), "arrow_bmp.cur")


def main():
    os.makedirs(OUT, exist_ok=True)
    print("writing", OUT)
    comic = make_pics()
    make_many()
    make_folders()
    make_arcs()
    make_lzh()
    make_gif()
    make_cursor()
    make_plugins(comic)
    for w in warnings:
        print("WARNING:", w)
    print("done" + (" (with warnings)" if warnings else ""))


if __name__ == "__main__":
    main()
