#!/usr/bin/env python3
"""Generate the QFuse logo files in docs/assets from one description.

The mark is a letter Q: a ring (requests go round as messages and replies)
with a folder inside it (a filesystem) and a tail in a second colour. The SVG
files are written with nothing but the standard library. The PNG files need
Pillow and a bold sans-serif font; they are skipped with a note if either is
missing, so the SVGs can always be regenerated.

    python3 scripts/make-logo.py
"""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'docs/assets'

# Colours shared with the demo video: mint accent, amber prompt, deep navy.
DARK = {'ring': '#70e5cf', 'tail': '#f5b041', 'folder': '#eaf0f5', 'ink': '#eaf0f5', 'dim': '#83a5bb'}
LIGHT = {'ring': '#0f766e', 'tail': '#d97706', 'folder': '#0b1118', 'ink': '#0b1118', 'dim': '#475569'}
NAVY = '#0b1118'
TAGLINE = 'Linux FUSE filesystems, native on QNX 8.0'

# Geometry of the mark in a 256 x 256 box.
# The tail starts inside the bowl and crosses the ring, as a Q's does; a tail
# attached to the outside makes the mark read as a magnifying glass.
CENTRE, RADIUS, STROKE = (120, 116), 72, 32
TAIL = ((158, 154), (197, 193))
FOLDER_TAB = (84, 85, 112, 106, 6)   # left, top, right, bottom, corner radius
FOLDER_BODY = (84, 96, 142, 136, 7)


def mark_svg(colours, dx=0, dy=0, scale=1.0):
    tl, tt, tr, tb, tc = FOLDER_TAB
    left, top, right, bottom, corner = FOLDER_BODY
    (x1, y1), (x2, y2) = TAIL
    return (f'<g transform="translate({dx} {dy}) scale({scale})">'
            f'<circle cx="{CENTRE[0]}" cy="{CENTRE[1]}" r="{RADIUS}" fill="none" stroke="{colours["ring"]}" stroke-width="{STROKE}"/>'
            f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{colours["tail"]}" stroke-width="{STROKE}" stroke-linecap="round"/>'
            f'<rect x="{tl}" y="{tt}" width="{tr - tl}" height="{tb - tt}" rx="{tc}" fill="{colours["folder"]}"/>'
            f'<rect x="{left}" y="{top}" width="{right - left}" height="{bottom - top}" rx="{corner}" fill="{colours["folder"]}"/>'
            '</g>')


def badge_svg():
    return ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 256 256" role="img" aria-label="QFuse">'
            f'<rect width="256" height="256" rx="56" fill="{NAVY}"/>'
            + mark_svg(DARK, 10, 10, 0.92) + '</svg>\n')


def lockup_svg(colours):
    font = "-apple-system, 'SF Pro Display', 'Segoe UI', 'Helvetica Neue', Arial, sans-serif"
    return ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 760 200" role="img" aria-label="QFuse">'
            + mark_svg(colours, 4, 4, 0.75) +
            f'<text x="212" y="122" font-family="{font}" font-size="112" font-weight="700" letter-spacing="-2">'
            f'<tspan fill="{colours["ring"]}">Q</tspan><tspan fill="{colours["ink"]}">Fuse</tspan></text>'
            f'<text x="216" y="166" font-family="{font}" font-size="25" font-weight="500" fill="{colours["dim"]}">{TAGLINE}</text>'
            '</svg>\n')


def draw_mark(image, colours, x, y, size, supersample=4):
    """Paint the mark into a size x size square at (x, y) of an RGBA image."""
    from PIL import Image, ImageDraw
    n = size * supersample
    k = n / 256
    layer = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    cx, cy = CENTRE
    outer, inner = RADIUS + STROKE / 2, RADIUS - STROKE / 2
    d.ellipse([(cx - outer) * k, (cy - outer) * k, (cx + outer) * k, (cy + outer) * k], fill=colours['ring'])
    d.ellipse([(cx - inner) * k, (cy - inner) * k, (cx + inner) * k, (cy + inner) * k], fill=(0, 0, 0, 0))
    (x1, y1), (x2, y2) = TAIL
    d.line([x1 * k, y1 * k, x2 * k, y2 * k], fill=colours['tail'], width=round(STROKE * k))
    half = STROKE / 2
    for px, py in TAIL:
        d.ellipse([(px - half) * k, (py - half) * k, (px + half) * k, (py + half) * k], fill=colours['tail'])
    tl, tt, tr, tb, tc = FOLDER_TAB
    d.rounded_rectangle([tl * k, tt * k, tr * k, tb * k], radius=tc * k, fill=colours['folder'])
    left, top, right, bottom, corner = FOLDER_BODY
    d.rounded_rectangle([left * k, top * k, right * k, bottom * k], radius=corner * k, fill=colours['folder'])
    layer = layer.resize((size, size), Image.LANCZOS)
    image.alpha_composite(layer, (x, y))


def bold_font(size, weight='bold'):
    from PIL import ImageFont
    candidates = [('/System/Library/Fonts/HelveticaNeue.ttc', 1 if weight == 'bold' else 0),
                  ('/System/Library/Fonts/Supplemental/Arial Bold.ttf' if weight == 'bold'
                   else '/System/Library/Fonts/Supplemental/Arial.ttf', 0),
                  ('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf' if weight == 'bold'
                   else '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf', 0)]
    for path, index in candidates:
        if Path(path).is_file():
            return ImageFont.truetype(path, size, index=index)
    return None


def card_png(width, height, name, lines):
    """A dark card: mark, wordmark, tagline and optional detail lines."""
    from PIL import Image, ImageDraw
    image = Image.new('RGBA', (width, height), NAVY)
    d = ImageDraw.Draw(image)
    unit = min(height / 640, width / 1280)
    mark = round(250 * unit)
    word = bold_font(round(190 * unit))
    small = bold_font(round(40 * unit), 'regular')
    detail = bold_font(round(30 * unit), 'regular')
    if not word:
        return False
    q = d.textlength('Q', font=word)
    total = mark + round(34 * unit) + d.textlength('QFuse', font=word)
    left = round((width - total) / 2)
    block = mark + (round(150 * unit) if lines else round(70 * unit))
    top = round((height - block) / 2)
    draw_mark(image, DARK, left, top, mark)
    tx = left + mark + round(34 * unit)
    ty = top + round(18 * unit)
    d.text((tx, ty), 'Q', font=word, fill=DARK['ring'])
    d.text((tx + q, ty), 'Fuse', font=word, fill=DARK['ink'])
    y = top + mark + round(20 * unit)
    d.text((width / 2, y), TAGLINE, font=small, fill=DARK['dim'], anchor='ma')
    y += round(70 * unit)
    for line in lines:
        d.text((width / 2, y), line, font=detail, fill=DARK['ink'], anchor='ma')
        y += round(44 * unit)
    image.convert('RGB').save(OUT / name, optimize=True)
    return True


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / 'qfuse-mark.svg').write_text(badge_svg())
    (OUT / 'qfuse-logo-dark.svg').write_text(lockup_svg(DARK))
    (OUT / 'qfuse-logo-light.svg').write_text(lockup_svg(LIGHT))
    written = ['qfuse-mark.svg', 'qfuse-logo-dark.svg', 'qfuse-logo-light.svg']
    try:
        from PIL import Image
    except ImportError:
        print('Pillow is not installed: wrote the SVG files only.')
        print('\n'.join(written))
        return 0
    badge = Image.new('RGBA', (512, 512), (0, 0, 0, 0))
    from PIL import ImageDraw
    ImageDraw.Draw(badge).rounded_rectangle([0, 0, 511, 511], radius=112, fill=NAVY)
    draw_mark(badge, DARK, 20, 20, 471)
    badge.save(OUT / 'qfuse-mark-512.png', optimize=True)
    written.append('qfuse-mark-512.png')
    detail = ['exFAT in 7 added lines  ·  SSHFS unchanged  ·  bindfs in 4',
              'Kill a driver mid-write: it is checked and served again']
    for width, height, name, lines in ((1280, 640, 'qfuse-social.png', []), (1500, 1000, 'qfuse-devpost.png', detail)):
        if card_png(width, height, name, lines):
            written.append(name)
        else:
            print(f'No bold sans-serif font found: skipped {name}.')
    print('\n'.join(written))
    return 0


if __name__ == '__main__':
    sys.exit(main())
