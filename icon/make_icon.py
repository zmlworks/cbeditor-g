"""CBEditor-G icon: white background removal, crop, square canvas, multi-size .ico (+ preview sheet).
usage: python3 make_icon.py   (needs Pillow + numpy; input source.png, output cbeditorg.ico, master.png, preview.png)"""
from PIL import Image, ImageDraw, ImageFilter
import numpy as np, io, struct

src = Image.open('source.png').convert('RGB')
a = np.asarray(src).astype(np.float32)
W, H = src.size
mn = a.min(axis=2)

# 1. background = the near-white region connected to the border (rings / paper inside the object are kept)
cand = Image.fromarray(((mn >= 246) * 255).astype(np.uint8)).copy()
for seed in [(0, 0), (W - 1, 0), (0, H - 1), (W - 1, H - 1)]:
    if cand.getpixel(seed) == 255: ImageDraw.floodfill(cand, seed, 128)
bg = np.asarray(cand) == 128

# 2. alpha: 0 on background; the antialiased rim (pixels touching the background) gets
#    color-to-alpha against white so it blends on any backdrop without a white halo
near = np.asarray(Image.fromarray((bg * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(5))) > 0
rim = near & ~bg
alpha = np.ones((H, W), np.float32); alpha[bg] = 0
ca = ((255 - a) / 255).max(axis=2)                        # minimal alpha that reproduces the pixel over white
alpha[rim] = np.minimum(1, ca[rim] * 1.15)                # slight boost: rims stay solid
rgb = a.copy()
k = rim & (alpha > 0.02)
rgb[k] = np.clip((a[k] - 255 * (1 - alpha[k, None])) / alpha[k, None], 0, 255)
rgba = np.dstack([rgb, alpha * 255]).round().astype(np.uint8)
img = Image.fromarray(rgba, 'RGBA')

# 3. crop to the object, centre on a square canvas with a small margin
ys, xs = np.nonzero(alpha > 0.03)
box = (xs.min(), ys.min(), xs.max() + 1, ys.max() + 1)
obj = img.crop(box)
side = int(max(obj.size) * 1.06)
master = Image.new('RGBA', (side, side), (0, 0, 0, 0))
master.alpha_composite(obj, ((side - obj.width) // 2, (side - obj.height) // 2))
master = master.resize((512, 512), Image.LANCZOS)
master.save('master.png', optimize=True)

def render(n, scale=1.0, dx=0.0, dy=0.0):
    # premultiplied downscale (no dark/white fringes); scale/dx/dy (in target pixels) let the
    # small sizes snap the chalk lines and the page edges onto whole pixel rows
    m = np.asarray(master).astype(np.float32) / 255
    pm = np.dstack([m[..., :3] * m[..., 3:], m[..., 3:]])
    big = n * 16
    f = 512 / (big * scale)                               # source px per supersampled px
    cx = 256 - (big / 2 + dx * 16) * f; cy = 256 - (big / 2 + dy * 16) * f
    chans = []
    for i in range(4):
        c = Image.fromarray((pm[..., i] * 255).round().astype(np.uint8))
        c = c.transform((big, big), Image.AFFINE, (f, 0, cx + big / 2 * f - big / 2 * f, 0, f, cy), Image.BICUBIC)
        chans.append(c.resize((n, n), Image.BOX))
    s = np.dstack([np.asarray(c).astype(np.float32) / 255 for c in chans])
    al = s[..., 3:]
    col = np.where(al > 1e-3, s[..., :3] / np.maximum(al, 1e-3), 0)
    return Image.fromarray(np.dstack([np.clip(col, 0, 1) * 255, al * 255]).round().astype(np.uint8), 'RGBA')

def crisp(im):
    # sharpness of the hinted render: strong row/column steps and opaque/transparent (not half) alpha
    a = np.asarray(im).astype(np.float32) / 255
    lum = (a[..., :3] * a[..., 3:]).mean(axis=2)
    g = np.abs(np.diff(lum, axis=0)).sum() + np.abs(np.diff(lum, axis=1)).sum()
    half = (a[..., 3] * (1 - a[..., 3])).sum()
    return g - 2 * half

# 16 px is drawn by hand (pixel grid): at that size a scaled render smears the three chalk lines
PIX16 = [
    "................",
    "....r.r..r.r....",
    "..gGRgRggRgRGg..",
    "..GgsgsggsgsgG..",
    "..GggggggggggG..",
    "..GgccccccccgG..",
    "..GggggggggggG..",
    "..GggggggggggG..",
    "..GgccccccccgG..",
    "..GggggggggggG..",
    "..GggggggggggG..",
    "..GgccccccccgG..",
    "..GggggggggggG..",
    "..dGGGGGGGGGGd..",
    "..pppppppppppp..",
    "..wwwwwwwwwwww..",
]
PAL16 = {'.': (0, 0, 0, 0), 'g': (31, 96, 72, 255), 'G': (20, 70, 52, 255), 'd': (20, 70, 52, 150),
         'c': (196, 206, 198, 255), 'r': (222, 222, 216, 255), 'R': (176, 176, 170, 255),
         's': (14, 48, 36, 255), 'p': (238, 231, 218, 255), 'w': (139, 88, 50, 255)}
# 24 px = the small icon at 144 DPI (title bar, taskbar small, Alt+Tab list): also hand-drawn
PIX24 = [
    "........................",
    ".....rR..rR..rR..rR.....",
    ".....rR..rR..rR..rR.....",
    "...dgrRggrRggrRggrRgd...",
    "...GgsSggsSggsSggsSgG...",
    "...GggggggggggggggggG...",
    "...GggggggggggggggggG...",
    "...GggccccccccccccggG...",
    "...GggCCCCCCCCCCCCggG...",
    "...GggggggggggggggggG...",
    "...GggggggggggggggggG...",
    "...GggccccccccccccggG...",
    "...GggCCCCCCCCCCCCggG...",
    "...GggggggggggggggggG...",
    "...GggggggggggggggggG...",
    "...GggccccccccccccggG...",
    "...GggCCCCCCCCCCCCggG...",
    "...GggggggggggggggggG...",
    "...dGGGGGGGGGGGGGGGGd...",
    "...pppppppppppppppppp...",
    "...qPPPPPPPPPPPPPPPPq...",
    "...wwwwwwwwwwwwwwwwww...",
    "...xWWWWWWWWWWWWWWWWx...",
    "........................",
]
PAL24 = dict(PAL16, C=(150, 170, 160, 255), S=(10, 36, 27, 255), P=(214, 206, 192, 255),
             q=(214, 206, 192, 150), W=(104, 62, 32, 255), x=(104, 62, 32, 150))
def pix(rows, pal):
    n = len(rows); im = Image.new('RGBA', (n, n))
    assert all(len(r) == n for r in rows)
    im.putdata([pal[ch] for row in rows for ch in row])
    return im
def pix16(): return pix(PIX16, PAL16)

def down(n):
    if n == 16: return pix16()
    if n == 24: return pix(PIX24, PAL24)
    if n >= 48:
        return render(n) if n == 48 else master.resize((n, n), Image.LANCZOS)
    best = None
    for sc in np.arange(0.90, 1.0001, 0.02):
        for dx in np.arange(-0.5, 0.5, 0.125):
            for dy in np.arange(-0.5, 0.5, 0.125):
                im = render(n, sc, dx, dy); c = crisp(im)
                if best is None or c > best[0]: best = (c, im, sc, dx, dy)
    print('size', n, 'hint scale %.2f dx %.3f dy %.3f' % best[2:])
    im = best[1]
    rgbp = im.convert('RGB').filter(ImageFilter.UnsharpMask(1, {16: 60, 24: 50, 32: 40}[n], 0))
    return Image.merge('RGBA', (*rgbp.split(), im.getchannel('A')))

sizes = [16, 24, 32, 48, 256]
imgs = {n: down(n) for n in sizes}
for n in sizes: imgs[n].save('size_%d.png' % n)

# 4. .ico: 16-48 as 32-bit BMP (DIB + AND mask), 256 as PNG
def dib(im):
    n = im.width
    px = np.asarray(im)[::-1]                              # bottom-up
    bgra = px[..., [2, 1, 0, 3]].tobytes()
    rowm = ((n + 31) // 32) * 4
    mask = bytearray()
    for y in range(n):
        bits = 0; row = bytearray(rowm)
        for x in range(n):
            if px[y, x, 3] == 0: row[x >> 3] |= 0x80 >> (x & 7)
        mask += row
    hdr = struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, len(bgra) + len(mask), 0, 0, 0, 0)
    return hdr + bgra + bytes(mask)
blobs = []
for n in sizes:
    if n == 256:
        # 256-colour palette PNG with tRNS alpha: 92 KB -> 17 KB, no visible change (preview.png)
        q = imgs[n].quantize(256, method=Image.Quantize.FASTOCTREE)
        b = io.BytesIO(); q.save(b, 'PNG', optimize=True); blobs.append((n, b.getvalue()))
    else: blobs.append((n, dib(imgs[n])))
out = struct.pack('<HHH', 0, 1, len(blobs)); off = 6 + 16 * len(blobs); body = b''
for n, d in blobs:
    out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(d), off); off += len(d); body += d
open('cbeditorg.ico', 'wb').write(out + body)

# 5. preview sheet: every size at 1:1 and 4x nearest (pixel check) on light and dark backdrops
cell = 280
sheet = Image.new('RGB', (cell * len(sizes), cell * 2 + 230), (255, 255, 255))
d = ImageDraw.Draw(sheet)
for row, (bgc, fg) in enumerate([((243, 243, 243), (40, 40, 40)), ((0x2B, 0x2B, 0x2B), (220, 220, 220))]):
    y0 = row * cell
    d.rectangle([0, y0, sheet.width, y0 + cell - 1], fill=bgc)
    for i, n in enumerate(sizes):
        im = imgs[n]
        big = im if n >= 128 else im.resize((n * 4 if n <= 32 else n * 2,) * 2, Image.NEAREST)
        if big.width > 220: big = big.resize((220, 220), Image.LANCZOS)
        x0 = i * cell + (cell - big.width) // 2
        sheet.paste(big, (x0, y0 + 20 + (220 - big.height) // 2), big)
        sheet.paste(im if n < 128 else im.resize((64, 64), Image.LANCZOS), (i * cell + 10, y0 + 10), im if n < 128 else im.resize((64, 64), Image.LANCZOS))
        d.text((i * cell + 10, y0 + cell - 18), '%dpx (%s)' % (n, '1:1 top-left, zoomed' if n < 128 else 'scaled'), fill=fg)
# title-bar / taskbar mock at 144 DPI (24 px small icon, 48 px large) on the app's colours
y0 = cell * 2
d.rectangle([0, y0, sheet.width, y0 + 230], fill=(0x3D, 0x01, 0x05))
sheet.paste(imgs[24], (16, y0 + 14), imgs[24]); d.text((48, y0 + 20), '   untitled.txt  (title bar mock, 24px @144dpi)', fill=(0xC6, 0xCF, 0xC6))
d.rectangle([0, y0 + 50, sheet.width, y0 + 230], fill=(0x00, 0x22, 0x18))
for j, n in enumerate([16, 24, 32, 48]):
    sheet.paste(imgs[n], (16 + j * 90, y0 + 80), imgs[n])
for j, n in enumerate([16, 24, 32, 48]):
    d.rectangle([700 + j * 90 - 4, y0 + 76, 700 + j * 90 + n + 3, y0 + 84 + n], fill=(255, 255, 255))
    sheet.paste(imgs[n], (700 + j * 90, y0 + 80), imgs[n])
d.text((16, y0 + 200), 'editor colours #002218 / #3D0105, and on white', fill=(0xC6, 0xCF, 0xC6))
sheet.save('preview.png', optimize=True)
print('ico bytes', len(out + body), [(n, len(dd)) for n, dd in blobs], 'bg px', int(bg.sum()), 'box', box)
