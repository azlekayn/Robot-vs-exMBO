"""Writes the "Resolution Patch - <size>" entries of patches/MBON.xml (Mobile Suit Gundam Extreme
VS. Maxi Boost ON 1.15) from the user's own eboot.

No game bytes are stored here or in the XML: every line is an Address/At plus OrigLen and
OrigHash, the SHA-256 of the original window. Run from the repository root, with a prepared
eboot or a dump:

  python3 tools/mbon_resolution_patches.py --eboot out/eboot.elf
  python3 tools/mbon_resolution_patches.py --game-dir ../CUSA18758-UPDATE

The game renders and lays out its whole picture at the chosen size (the addresses below are the
XML's PS4 virtual addresses; scripts/patches.py subtracts the 0x400000 eboot base):
- 0x688649 onwards: the scene targets the renderer creates through 0x69f880 (half size at
  0x68867a/0x688691); the five-screens-high one at 0x6887f6 keeps 1920x5400 (at 4K it was
  3840x10800 and the GPU address library faulted).
- 0x688446 and 0x6884d4: the display depth target and the buffer attributes beside it; 0x6883ff the
  display colour target.
- movabs pairs at 0x687e92 (the 3D pass's own size), 0x6880e9 and 0x689fe9.
- 0xba1d30: the screen size the display device starts from ({1920, 1080, 1920, 1080}, read once at
  0x65adab): the display buffers (VideoOut, 0x6723e2).
- the 2D layer's viewports, floats: 0xba1f00, 0xbc1c88, 0xbcd400 and a movabs at 0x6dfa19.
The movabs pairs and the 2D viewports are from mbport (github.com/johnnygentoo/MaxiboostPort,
scripts/patches.py), whose CUSA18758 1.15 executable is the same as this one.
Without FULL_PICTURE only the scene targets change and the game scales the scene into its 1080p
picture. 16:10 (1280x800) is left out until the camera's aspect follows it.
"""
import argparse
import hashlib
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XML = ROOT / 'patches/MBON.xml'
EBOOT_BASE = 0x400000
TITLE = 'Mobile Suit Gundam Extreme VS. Maxi Boost ON'

# (name in the menu, width, height, note)
SIZES = [
    ('720p', 1280, 720, ''),
    ('900p', 1600, 900, ''),
    ('1440p', 2560, 1440, ''),
    ('1800p', 3200, 1800, ''),
]

# (address, At, anchor length): W, H, W5 (five screens high), W2/H2 (half size). Only numbers;
# the original bytes live in the user's eboot and are referenced by their SHA-256.
SCENE = [
    (0x00a8864a, 8, 20, 'W'),
    (0x00a8864f, 16, 28, 'H'),
    (0x00a886b0, 12, 24, 'W'),
    (0x00a886b5, 16, 28, 'H'),
    (0x00a886e9, 12, 24, 'W'),
    (0x00a886ee, 8, 20, 'H'),
    (0x00a88812, 12, 24, 'W'),
    (0x00a88817, 16, 28, 'H'),
    (0x00a8882d, 12, 24, 'W'),
    (0x00a88832, 16, 28, 'H'),
    (0x00a88848, 12, 24, 'W'),
    (0x00a8884d, 16, 28, 'H'),
    (0x00a88863, 12, 24, 'W'),
    (0x00a88868, 16, 28, 'H'),
    (0x00a8890e, 8, 20, 'W'),
    (0x00a88913, 8, 20, 'H'),
    (0x00a8892c, 8, 20, 'W'),
    (0x00a88931, 16, 28, 'H'),
    (0x00a889ab, 12, 24, 'W'),
    (0x00a889b0, 8, 20, 'H'),
    (0x00a889e7, 12, 24, 'W'),
    (0x00a889ec, 16, 28, 'H'),
    (0x00a887f7, 8, 20, 'W'),
    (0x00a887fc, 8, 20, 'H5'),
    (0x00a88692, 8, 20, 'W2'),
    (0x00a88697, 8, 20, 'H2'),
    (0x00a8867b, 8, 20, 'W2'),
    (0x00a88680, 8, 20, 'H2'),
    # Display depth target (0x663d20) and the buffer attributes beside it.
    (0x00a88447, 8, 20, 'W'),
    (0x00a8844d, 8, 20, 'H'),
    (0x00a88453, 8, 20, 'W'),
    (0x00a88462, 8, 20, 'H'),
    (0x00a884d6, 8, 20, 'W'),
    (0x00a884da, 8, 20, 'H'),
]
# The whole picture at the chosen size (False: the 3D scene only, scaled into the 1080p picture).
FULL_PICTURE = True
# Float pairs of the whole picture: (address, At, anchor length). 0xba1f00 = (1920, 1080, 0, 1),
# the main view's viewport size and depth range, read once at renderer start (0x686526).
FLOAT_SIZES = [
    (0x00fa1f00, 16, 32),
    # The 2D layer's other viewports, from mbport: two {x, y, 1920, 1080, 0, 1} and a movabs (0x6dfa19).
    (0x00fc1c88, 16, 32),
    (0x00adfa1b, 16, 32),
    (0x00fcd400, 16, 32),
]
# The display colour target created at 0x6883ff (0x663210). (Its first resize raised NVIDIA Xid 13
# "WIDTH CT Violation": copies between images of different sizes, clamped in vk_runtime.cpp.)
DISPLAY_C = [
    (0x00a88400, 8, 20, 'W'),
    (0x00a88408, 8, 20, 'H'),
    (0x00a8840e, 8, 20, 'W'),
    (0x00a88414, 8, 20, 'H'),
    # Sizes as movabs pairs, from mbport (johnnygentoo/MaxiboostPort, scripts/patches.py, the same
    # 1.15 executable): 0x687e92 the 3D pass's own size (into r12), 0x6880e9 (rax), 0x689fe9 (rcx).
    (0x00a87e94, 8, 20, 'W'),
    (0x00a87e98, 8, 20, 'H'),
    (0x00a880eb, 8, 20, 'W'),
    (0x00a880ef, 8, 20, 'H'),
    (0x00a89feb, 8, 20, 'W'),
    (0x00a89fef, 8, 20, 'H'),
]
# Above 1080p the game's two GPU memory pools grow (from mbport): the 2 GiB one (render targets and
# textures, allocated at 0x685a66, mapped at 0x685aa6, its allocator 0x68615a/0x68620c/0x686246) to
# 3.75 GiB and the 1 GiB one (0x685982, 0x6859bf, 0x68605b; its first block 0x68606a) to 2 GiB.
# Without them 1800p stopped at start in a texture load (guest fault at 0x7af7e, address -1). The
# note asks for 4096 MB of direct memory on top of the retail 5056 (run.py's patch_requirements).
POOLS = [
    (0x00a85a67, 8, 20, 0xf0000000),
    (0x00a85aa7, 8, 20, 0xf0000000),
    (0x00a86160, 8, 20, 0xf0000000),
    (0x00a86212, 8, 20, 0xf0000000),
    (0x00a86247, 8, 20, 0xf0000000),
    (0x00a85983, 8, 20, 0x80000000),
    (0x00a859c0, 8, 20, 0x80000000),
    (0x00a8605b, 8, 20, 0x80000000),
    (0x00a8606a, 8, 20, 0x7fffffc0),
]
POOL_DMEM_MB = 4096
SCREEN = (0x00fa1d30, 16, 32)


def read_image(eboot, game_dir):
    """The prepared eboot's PT_LOAD image from an eboot.elf or a dump's eboot.bin."""
    sys.path.insert(0, str(ROOT / 'scripts'))
    import patches
    if eboot:
        source = Path(eboot).read_bytes()
    elif game_dir:
        import prepare
        source = (Path(game_dir) / 'eboot.bin').read_bytes()
        source, _header, _ph, _segments, _missing = prepare.parse_self(source)
    else:
        raise SystemExit('Pass --eboot <eboot.elf> or --game-dir <dump with eboot.bin>.')
    return patches.eboot_image(source)


def anchor_line(image, address, at, length, kind, value):
    """One clean Line: Address/At, the value (ours) and the original window's SHA-256."""
    start = address - EBOOT_BASE - at
    if start < 0 or start + length > len(image):
        raise SystemExit(f'{address:#x}: the anchor window is outside this eboot')
    digest = hashlib.sha256(image[start:start + length]).hexdigest()
    return (f'            <Line Type="{kind}" Address="{address:#010x}" Value="{value}" '
            f'OrigLen="{length}" OrigHash="sha256:{digest}" At="{at}"/>')


def entry(name, w, h, note, image):
    values = {'W': w, 'H': h, 'H5': h * 5, 'W2': w // 2, 'H2': h // 2}
    if FULL_PICTURE:
        text = (f'Renders at {w}x{h}: the 3D scene, menus and HUD, and the picture the game hands to '
                f'the display.{note}')
    else:
        text = (f'Renders the 3D scene at {w}x{h}. The game scales it to its 1920x1080 picture, where '
                'the menus and HUD are drawn' + (', so above 1080p this is supersampling.' if h > 1080 else '.'))
    pools = FULL_PICTURE and w * h > 1920 * 1080
    if pools:
        text += f' Requires setting DMEM to {POOL_DMEM_MB} MB.'
    lines = [f'    <Metadata Title="{TITLE}" Name="Resolution Patch - {name}" Note="{text}" '
             'Author="Robot vs exMBO" PatchVer="2.0" AppVer="01.15" AppElf="eboot.bin" isEnabled="false">',
             '        <PatchList>']
    # The whole picture leaves the five-screens-high target (H5) alone, as mbport does: at 4K it was
    # 3840x10800 and the GPU address library faulted.
    lines_of = [line for line in SCENE + DISPLAY_C if line[3] != 'H5'] if FULL_PICTURE else SCENE[:-6]
    for address, at, length, kind in lines_of:
        lines.append(anchor_line(image, address, at, length, 'bytes32', f'{values[kind]:#010x}'))
    screen = b''.join(v.to_bytes(4, 'little') for v in (w, h, w, h)).hex()
    if FULL_PICTURE:
        lines.append(anchor_line(image, SCREEN[0], SCREEN[1], SCREEN[2], 'bytes', screen))
    if FULL_PICTURE:
        for address, at, length in FLOAT_SIZES:
            value = struct.pack('<2f', w, h).hex()
            lines.append(anchor_line(image, address, at, length, 'bytes', value))
    if pools:
        for address, at, length, value in POOLS:
            lines.append(anchor_line(image, address, at, length, 'bytes32', f'{value:#010x}'))
    lines += ['        </PatchList>', '    </Metadata>']
    return '\n'.join(lines) + '\n'


def main():
    global FULL_PICTURE
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--eboot', type=Path, help='prepared eboot.elf (read only)')
    parser.add_argument('--game-dir', type=Path, help='dump folder with eboot.bin (read only)')
    parser.add_argument('--full', type=Path, metavar='OUT',
                        help='development: write the whole-picture entries, 1280x800 included, to OUT')
    args = parser.parse_args()
    if args.full:
        FULL_PICTURE = True
        out = args.full
        if not any(size[0] == '1280x800' for size in SIZES):
            SIZES.insert(2, ('1280x800', 1280, 800, ' 16:10, the Steam Deck screen.'))
    else:
        out = XML
    image = read_image(args.eboot, args.game_dir)
    text = XML.read_text()
    first = re.search(r'    <Metadata [^>]*Name="Resolution Patch - ', text)
    end = text.rindex('</Patch>')
    head = text[:first.start()] if first else text[:end]
    out.write_text(head + ''.join(entry(*size, image) for size in SIZES) + text[end:])
    print(f'{out}: {len(SIZES)} resolution patches, clean Address/At + SHA-256 anchors')


if __name__ == '__main__':
    main()
