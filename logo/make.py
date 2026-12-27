"""Draws logo.svg for the README and the web console's icon.svg.
Plain shapes only: no text, fonts, gradients or url(), which the console refuses.
Usage: python3 logo/make.py, then src/console/embed.sh"""
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CARD, BORDER = '#0f141c', '#2b3545'
RED, WHITE, BLUE, INK = '#e63946', '#eef2f7', '#3b82f6', '#f8fafc'

# The mark: a stack of three storage layers, drawn in a 128 x 128 box.
MARK = f'''<path fill="{RED}" d="M64 19L108 43L64 67L20 43Z"/>
<path fill="{WHITE}" d="M20 51L64 75L108 51V64L64 88L20 64Z"/>
<path fill="{BLUE}" d="M20 72L64 96L108 72V85L64 109L20 85Z"/>'''

# Letters are 60 high. B is filled; S and 3 are strokes of the same weight.
B = ('M0 0H27C38 0 44.5 6.500 44.5 15.500C44.5 21.500 41.500 26 36.500 28.500C43 30.500 47 36 47 43.500'
     'C47 53.500 39.500 60 28 60H0ZM12.500 12V23.500H26C30 23.500 32 21.200 32 17.750S30 12 26 12Z'
     'M12.500 35V48H27C31.800 48 34.500 45.500 34.500 41.500S31.800 35 27 35Z')
S = ('M39.500 13.500C36 8.500 30 6 23 6C13.500 6 7 10.500 7 17.500C7 24.500 13 27.300 23.500 29.700'
     'C34.500 32.200 40 35.500 40 42.500C40 49.500 33 54 23 54C15.500 54 9 51 5 45.500')
THREE = ('M5.500 13.500C9 8.800 14.500 6 22 6C31 6 37 10.700 37 17.700C37 24.700 31 29.500 21.500 29.500H14'
         'M21.500 29.500C32 29.500 38.500 34.500 38.500 42C38.500 49.200 32 54 22 54C14.500 54 8.500 51.500 4.500 46.500')


def stroke(d, x, colour):
    return f'<path transform="translate({x} 30)" fill="none" stroke="{colour}" stroke-width="12" d="{d}"/>'


def svg(name, width, height, radius, body):
    (ROOT / name).write_text(f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}" role="img" aria-label="BS3">
<rect x="1" y="1" width="{width - 2}" height="{height - 2}" rx="{radius}" fill="{CARD}" stroke="{BORDER}" stroke-width="2"/>
{body}
</svg>
''')


svg('logo/logo.svg', 360, 120, 22, '\n'.join([
    f'<g transform="translate(29.500 4.960) scale(0.86)">\n{MARK}\n</g>',
    f'<path transform="translate(148 30)" fill="{INK}" fill-rule="evenodd" d="{B}"/>',
    stroke(S, 208, INK),
    stroke(THREE, 268, RED),
]))
svg('src/console/site/icon.svg', 128, 128, 26, MARK)
