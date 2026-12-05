"""Draw the Xbox button cells that Robot vs exMBO lays over MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON's
PlayStation button atlas.

The atlas is the 512x192 R8G8B8A8 texture of the NUF font CRC32_3A06AC3D (archives/AD/AD4E0303.bin,
the same glyphs in the base game and update 1.15); its guest bytes' CRC32 is below. Each cell here
covers one PlayStation glyph of it and is drawn from scratch (no game art): the GPU core writes
these texels over the game's texture after each upload of it (EXMBO_GLYPH_ATLAS,
texture_cache.cpp). The rest of the atlas (d-pads, check mark, rumble icons) stays the game's.

usage: python3 -I tools/brand/make_mbon_glyphs.py [atlas.raw]
  writes assets/glyphs/mbon_xbox.spg; with the decoded atlas (a development dump: EXMBO_TEX_CENSUS,
  331d140a_512x192_f37.raw) also writes a preview of the result next to it.
"""
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'assets' / 'glyphs' / 'mbon_xbox.spg'
WIDTH, HEIGHT = 512, 192
RGBA8 = 37  # vk::Format::eR8G8B8A8Unorm
GUEST_CRC = 0x331d140a  # CRC32 of the atlas' guest bytes (CUSA18683 1.15)

FONT_PATHS = ['/usr/share/fonts/TTF/DejaVuSans-Bold.ttf', '/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf',
              '/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf',
              '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf']
FONT_PATHS.append('/usr/share/fonts/liberation-sans-fonts/LiberationSans-Bold.ttf')
SANS_PATHS = [p.replace('-Bold', '') for p in FONT_PATHS[:-1]] + [
    '/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf']

A, B, X, Y = (96, 187, 70), (227, 68, 57), (64, 128, 228), (240, 190, 46)
DISC = (50, 50, 52)
RIM = (128, 128, 132)
PILL = (16, 16, 18)
BOX = (45, 45, 47)
BOX_EDGE = (30, 22, 16)
WHITE = (238, 238, 238)
ARROW = (250, 240, 0)

# Cells (x0, y0, x1, y1, exclusive ends) over the PlayStation glyphs, found from the atlas' alpha.
FACE = {'cross': ((479, 2, 509, 32), 'A', A), 'circle': ((251, 43, 281, 73), 'B', B),
        'square': ((215, 80, 245, 110), 'X', X), 'triangle': ((467, 113, 497, 143), 'Y', Y)}
SHOULDER = {'R1': ((2, 150, 44, 172), 'RB'), 'L1': ((77, 149, 119, 171), 'LB'),
            'L2': ((122, 150, 164, 172), 'LT'), 'R2': ((167, 150, 209, 172), 'RT')}
STICK = {'L3': ((470, 39, 504, 71), 'LS'), 'R3': ((280, 113, 314, 145), 'RS')}
# Text buttons: START, SELECT, SHARE and the touch pad in four languages; the touch pad press is
# the View button on an Xbox pad.
LABEL = [((2, 43, 99, 77), 'Menu'), ((364, 2, 476, 36), 'View'), ((364, 39, 467, 73), 'View'),
         ((2, 80, 137, 114), 'View'), ((102, 43, 248, 77), 'View'), ((251, 76, 485, 110), 'View'),
         ((140, 113, 277, 147), 'View')]
OPTIONS = (77, 117, 137, 146)   # "OPTIONS" over a small button
GUIDE = (327, 2, 361, 37)       # the PS button
PAD_POINTER = (289, 40, 329, 72)  # a controller with an arrow at its touch pad
PAD_WAVES = (411, 146, 453, 174)  # a controller between rumble arcs (the arcs stay)

SCALE = 4  # supersampling


def font(px, bold=True):
    for path in FONT_PATHS if bold else SANS_PATHS:
        if Path(path).exists():
            return ImageFont.truetype(path, px)
    raise SystemExit('need DejaVu Sans or Liberation Sans')


def canvas(box):
    w, h = box[2] - box[0], box[3] - box[1]
    image = Image.new('RGBA', (w * SCALE, h * SCALE), (0, 0, 0, 0))
    return image, ImageDraw.Draw(image), w * SCALE, h * SCALE


def text_center(draw, cx, cy, text, px, fill, bold=True):
    f = font(px, bold)
    l, t, r, b = draw.textbbox((0, 0), text, font=f)
    draw.text((cx - (l + r) / 2, cy - (t + b) / 2), text, font=f, fill=fill)


def done(image, box):
    return image.resize((box[2] - box[0], box[3] - box[1]), Image.LANCZOS)


def face(box, letter, colour):
    image, d, w, h = canvas(box)
    m = SCALE
    d.ellipse((m, m, w - m - 1, h - m - 1), fill=DISC, outline=RIM, width=2 * SCALE)
    text_center(d, w / 2, h / 2 + SCALE / 2, letter, int(h * 0.62), colour)
    return done(image, box)


def pill(box, label):
    image, d, w, h = canvas(box)
    m = SCALE
    d.rounded_rectangle((m, 0, w - m - 1, h - m - 1), radius=h // 3, fill=PILL, outline=RIM,
                        width=2 * SCALE)
    text_center(d, w / 2, h / 2 - SCALE, label, int(h * 0.62), WHITE)
    return done(image, box)


def stick(box, label):
    image, d, w, h = canvas(box)
    s = SCALE
    top = 5 * s  # room for the arrow
    d.ellipse((s, top, w - s - 1, h - s - 1), fill=DISC, outline=RIM, width=2 * s)
    d.polygon([(w / 2 - 7 * s, 0), (w / 2 + 7 * s, 0), (w / 2, 8 * s)], fill=ARROW)
    text_center(d, w / 2, (top + h) / 2, label, int((h - top) * 0.5), WHITE)
    return done(image, box)


def label(box, text):
    image, d, w, h = canvas(box)
    s = SCALE
    d.rounded_rectangle((0, 0, w - 1, h - 1), radius=7 * s, fill=BOX_EDGE)
    d.rounded_rectangle((3 * s, 3 * s, w - 3 * s - 1, h - 3 * s - 1), radius=5 * s, fill=BOX)
    text_center(d, w / 2, h / 2, text, int(h * 0.55), WHITE, bold=False)
    return done(image, box)


def menu_button(box):
    """The Menu button (three lines) under its name, as OPTIONS is drawn over its button."""
    image, d, w, h = canvas(box)
    s = SCALE
    f = font(7 * s)
    l, t, r, b = d.textbbox((0, 0), 'MENU', font=f)
    x, y = (w - (r - l)) / 2 - l, s - t
    for ox, oy in ((-s, 0), (s, 0), (0, -s), (0, s), (-s, -s), (s, s), (-s, s), (s, -s)):
        d.text((x + ox, y + oy), 'MENU', font=f, fill=(0, 0, 0))
    d.text((x, y), 'MENU', font=f, fill=WHITE)
    r0 = 9 * s
    cx, cy = w / 2, h - r0 - s
    d.ellipse((cx - r0, cy - r0, cx + r0, cy + r0), fill=DISC, outline=RIM, width=s)
    for dy in (-3, 0, 3):
        d.line((cx - 4 * s, cy + dy * s, cx + 4 * s, cy + dy * s), fill=WHITE, width=int(1.4 * s))
    return done(image, box)


def guide(box):
    image, d, w, h = canvas(box)
    s = SCALE
    d.ellipse((s, s, w - s - 1, h - s - 1), fill=DISC, outline=RIM, width=2 * s)
    r = w * 0.27
    cx, cy = w / 2, h / 2
    d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=WHITE, width=int(2.2 * s))
    k = r * 0.62
    d.line((cx - k, cy - k, cx + k, cy + k), fill=WHITE, width=int(2.6 * s))
    d.line((cx - k, cy + k, cx + k, cy - k), fill=WHITE, width=int(2.6 * s))
    return done(image, box)


def controller(d, x0, y0, x1, y1, s, view=False):
    """An Xbox-shaped pad: a wide body, two round grips, a white View button when asked."""
    w, h = x1 - x0, y1 - y0
    grip = w * 0.30
    for gx in (x0, x1 - grip):
        d.ellipse((gx, y0 + h * 0.30, gx + grip, y1), fill=RIM)
    d.rounded_rectangle((x0 + w * 0.08, y0, x1 - w * 0.08, y0 + h * 0.72), radius=h * 0.3, fill=RIM)
    i = 1.6 * s
    for gx in (x0, x1 - grip):
        d.ellipse((gx + i, y0 + h * 0.30 + i, gx + grip - i, y1 - i), fill=PILL)
    d.rounded_rectangle((x0 + w * 0.08 + i, y0 + i, x1 - w * 0.08 - i, y0 + h * 0.72 - i),
                        radius=h * 0.3 - i, fill=PILL)
    if view:
        vx, vy = x0 + w * 0.40, y0 + h * 0.30
        d.ellipse((vx - 2.5 * s, vy - 2.5 * s, vx + 2.5 * s, vy + 2.5 * s), fill=WHITE)
        return vx
    return None


def pad_pointer(box):
    image, d, w, h = canvas(box)
    s = SCALE
    vx = controller(d, s, 7 * s, w - s, h - s, s, view=True)
    d.polygon([(vx - 6 * s, 0), (vx + 6 * s, 0), (vx, 7 * s)], fill=ARROW)
    return done(image, box)


def pad_waves(box):
    image, d, w, h = canvas(box)
    s = SCALE
    controller(d, s, 3 * s, w - s, h - 2 * s, s)
    return done(image, box)


def cells():
    out = []
    for box, letter, colour in FACE.values():
        out.append((box, face(box, letter, colour)))
    for box, name in SHOULDER.values():
        out.append((box, pill(box, name)))
    for box, name in STICK.values():
        out.append((box, stick(box, name)))
    for box, text in LABEL:
        out.append((box, label(box, text)))
    out.append((OPTIONS, menu_button(OPTIONS)))
    out.append((GUIDE, guide(GUIDE)))
    out.append((PAD_POINTER, pad_pointer(PAD_POINTER)))
    out.append((PAD_WAVES, pad_waves(PAD_WAVES)))
    return out


def spg(cell_list):
    data = bytearray(b'SPG2' + struct.pack('<IIIQI', WIDTH, HEIGHT, RGBA8, GUEST_CRC, len(cell_list)))
    for box, image in cell_list:
        x0, y0, x1, y1 = box
        data += struct.pack('<5I', 0, x0, y0, x1 - x0, y1 - y0)
        data += image.convert('RGBA').tobytes()
    return bytes(data)


def main():
    cell_list = cells()
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(spg(cell_list))
    print(f'{OUT}: {len(cell_list)} cells')
    if len(sys.argv) > 1:
        atlas = Image.frombytes('RGBA', (WIDTH, HEIGHT), Path(sys.argv[1]).read_bytes()[:WIDTH * HEIGHT * 4])
        for (x0, y0, x1, y1), image in cell_list:
            atlas.paste(image, (x0, y0))
        preview = Image.new('RGBA', atlas.size, (60, 60, 60, 255))
        preview.alpha_composite(atlas)
        path = Path(sys.argv[1]).with_suffix('.xbox.png')
        preview.resize((WIDTH * 2, HEIGHT * 2), Image.NEAREST).convert('RGB').save(path)
        print(f'preview: {path}')


if __name__ == '__main__':
    main()
