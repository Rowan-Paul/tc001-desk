#!/usr/bin/env python3
"""Render desk-display pages to a PNG, to judge a design before flashing.

    .venv/bin/python preview.py out.png "CLAUDE|D97757|17|17|0" "CPU|C8C8C8|22|-1|1"

Each page is "label|RRGGBB|value|bar|sprite", the same format desk.py sends.
Sprite 1 is the cat, 2 the clock (at the current time). A page starting with "@" is a picture, as built
by desk.image_page().
"""
import pathlib
import re
import sys
import time

from PIL import Image, ImageDraw

HERE = pathlib.Path(__file__).resolve().parent
FONT_FILE = HERE / ".pio/libdeps/tc001/Adafruit GFX Library/Fonts/TomThumb.h"
WIDTH, HEIGHT, SCALE, GAP = 32, 8, 18, 14
WHITE, DIM, RED = (200, 200, 200), (40, 40, 40), (255, 30, 30)
CAT_WIDTH = 11


def load_font():
    """Parse the Adafruit GFX font header: bitmap bytes and the glyph table."""
    source = FONT_FILE.read_text()
    source = re.sub(r"#if \(TOMTHUMB_USE_EXTENDED\).*?#endif", "", source, flags=re.S)
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)  # comments hold hex codes too
    bitmap_text = source[source.index("TomThumbBitmaps"):source.index("TomThumbGlyphs")]
    bitmap = [int(value, 16) for value in re.findall(r"0x[0-9A-Fa-f]{2}", bitmap_text)]
    glyph_text = source[source.index("TomThumbGlyphs"):]
    glyphs = [tuple(int(number) for number in match)
              for match in re.findall(r"\{\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+)\s*\}", glyph_text)]
    return bitmap, glyphs


def sprite_frames():
    """The first cat frame and the clock, read straight from the firmware source."""
    source = (HERE / "src/main.cpp").read_text()
    start = source.index("CAT_FRAMES[")
    cat = re.findall(r'"([.#]{%d})"' % CAT_WIDTH, source[start:source.index("CAT_ORDER[", start)])[:HEIGHT]
    start = source.index("CLOCK_DIGITS[")
    digits = re.findall(r'"([.#]{3})"', source[start:source.index("enum Sprite", start)])
    clock = [["."] * CAT_WIDTH for _ in range(HEIGHT)]
    for index, char in enumerate(time.strftime("%H%M")):
        x, y = 2 + 4 * (index % 2), 4 * (index // 2)
        for row, cells in enumerate(digits[int(char) * 4:int(char) * 4 + 4]):
            for column, cell in enumerate(cells):
                if cell == "#":
                    clock[y + row][x + column] = "h" if index < 2 else "m"
    return {"1": cat, "2": ["".join(row) for row in clock]}


def draw_text(pixels, font, x, baseline, text, color):
    bitmap, glyphs = font
    for char in text:
        offset, width, height, advance, x_offset, y_offset = glyphs[ord(char) - 0x20]
        bit = 0
        for row in range(height):
            for column in range(width):
                if bitmap[offset + bit // 8] & (0x80 >> (bit % 8)):
                    pixels[(x + x_offset + column, baseline + y_offset + row)] = color
                bit += 1
        x += advance
    return x


def render_image(spec):
    data, palette = spec[1:].split("|")
    colors = [tuple(int(palette[index + offset:index + offset + 2], 16) for offset in (0, 2, 4))
              for index in range(0, len(palette), 6)]
    return {(index % WIDTH, index // WIDTH): colors[int(char, 16)]
            for index, char in enumerate(data) if char != "."}


def render_page(spec, font, frames):
    if spec.startswith("@"):
        return render_image(spec)
    label, color, value, bar, sprite, *rest = spec.split("|")
    rgb = lambda text: tuple(int(text[index:index + 2], 16) for index in (0, 2, 4))
    color = rgb(color)
    value_color = rgb(rest[0]) if rest and rest[0] else WHITE
    bar = int(bar)
    pixels = {}
    x = 0
    if sprite in frames:
        for y, row in enumerate(frames[sprite]):
            for column, char in enumerate(row):
                if char != ".":
                    pixels[(column, y)] = (255, 201, 23) if char == "m" else WHITE
        x = CAT_WIDTH + 1
    draw_text(pixels, font, x, 6, label, color)
    draw_text(pixels, font, WIDTH - 4 * len(value) + 1, 6, value, value_color)
    if bar >= 0:
        filled = max(1, bar * WIDTH // 100) if bar > 0 else 0
        for column in range(WIDTH):
            pixels[(column, 7)] = (RED if bar >= 90 else color) if column < filled else DIM
    return pixels


def main():
    out, specs = sys.argv[1], sys.argv[2:]
    font, frames = load_font(), sprite_frames()
    page_height = HEIGHT * SCALE + GAP
    image = Image.new("RGB", (WIDTH * SCALE + 2 * GAP, len(specs) * page_height + GAP), (24, 24, 24))
    canvas = ImageDraw.Draw(image)
    for index, spec in enumerate(specs):
        top = GAP + index * page_height
        canvas.rectangle([GAP - 4, top - 4, GAP + WIDTH * SCALE + 3, top + HEIGHT * SCALE + 3], fill=(0, 0, 0))
        pixels = render_page(spec, font, frames)
        for y in range(HEIGHT):
            for x in range(WIDTH):
                left, upper = GAP + x * SCALE, top + y * SCALE
                canvas.ellipse([left + 2, upper + 2, left + SCALE - 3, upper + SCALE - 3],
                               fill=pixels.get((x, y), (14, 14, 14)))
    image.save(out)


if __name__ == "__main__":
    main()
