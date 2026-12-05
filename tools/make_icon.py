#!/usr/bin/env python3
"""Generate src/forcekill.ico: a red gradient tile with a white power glyph.

Pure standard library so the icon stays reproducible without Pillow: shapes are
sampled 4x4 per pixel and alpha comes from the tile's coverage, which is what
keeps the small tray sizes from turning into a blob.
"""

import math
import struct
from pathlib import Path

SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)
SUPERSAMPLE = 4
TOP = (0xF6, 0x62, 0x4B)
BOTTOM = (0xA3, 0x14, 0x21)
GLYPH = (0xFF, 0xFF, 0xFF)


def inside_rounded_rect(x, y, width, height, radius):
    if x < 0 or y < 0 or x > width or y > height:
        return False
    cx = min(max(x, radius), width - radius)
    cy = min(max(y, radius), height - radius)
    return (x - cx) ** 2 + (y - cy) ** 2 <= radius * radius


def distance_to_segment(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    length_squared = dx * dx + dy * dy
    if length_squared == 0:
        return math.hypot(px - ax, py - ay)
    t = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / length_squared))
    return math.hypot(px - (ax + t * dx), py - (ay + t * dy))


def inside_glyph(px, py, size):
    """The power symbol: an open ring plus the bar that breaks it at the top."""
    cx, cy = size / 2.0, size * 0.545
    radius = size * 0.235
    half_stroke = max(0.5, size * 0.062) / 2.0
    gap = 0.62  # radians either side of straight up

    dx, dy = px - cx, py - cy
    if abs(math.hypot(dx, dy) - radius) <= half_stroke:
        angle = math.atan2(dx, -dy)
        if abs(angle) >= gap:
            return True

    bar_top = cy - radius * 1.34
    bar_bottom = cy - radius * 0.12
    return distance_to_segment(px, py, cx, bar_top, cx, bar_bottom) <= half_stroke


def render_pixels(size):
    radius = size * 0.235
    samples = SUPERSAMPLE * SUPERSAMPLE

    rows = []
    for y in range(size):
        row = bytearray()
        mix = (y + 0.5) / size
        base = tuple(top + (bottom - top) * mix for top, bottom in zip(TOP, BOTTOM))
        for x in range(size):
            inside = 0
            glyph_hits = 0
            for sy in range(SUPERSAMPLE):
                for sx in range(SUPERSAMPLE):
                    px = x + (sx + 0.5) / SUPERSAMPLE
                    py = y + (sy + 0.5) / SUPERSAMPLE
                    if not inside_rounded_rect(px, py, size, size, radius):
                        continue
                    inside += 1
                    if inside_glyph(px, py, size):
                        glyph_hits += 1
            if inside == 0:
                row += bytes((0, 0, 0, 0))
                continue
            blend = glyph_hits / inside
            red = int(round(base[0] * (1 - blend) + GLYPH[0] * blend))
            green = int(round(base[1] * (1 - blend) + GLYPH[1] * blend))
            blue = int(round(base[2] * (1 - blend) + GLYPH[2] * blend))
            alpha = int(round((inside / samples) * 255))
            row += bytes((blue, green, red, alpha))
        rows.append(row)

    # 32bpp DIBs are stored bottom-up.
    return b"".join(reversed(rows))


def dib_image(size):
    pixels = render_pixels(size)
    header = struct.pack(
        "<IiiHHIIiiII",
        40,        # biSize
        size,      # biWidth
        size * 2,  # biHeight (colour + mask)
        1,         # biPlanes
        32,        # biBitCount
        0,         # biCompression
        len(pixels),
        0, 0, 0, 0,
    )
    mask_row_bytes = ((size + 31) // 32) * 4
    mask = bytes(mask_row_bytes * size)
    return header + pixels + mask


def main():
    images = [(size, dib_image(size)) for size in SIZES]

    header = struct.pack("<HHH", 0, 1, len(images))
    offset = len(header) + 16 * len(images)
    entries = bytearray()
    payload = bytearray()
    for size, data in images:
        dimension = 0 if size >= 256 else size
        entries += struct.pack("<BBBBHHII", dimension, dimension, 0, 0, 1, 32, len(data), offset)
        payload += data
        offset += len(data)

    target = Path(__file__).resolve().parent.parent / "src" / "forcekill.ico"
    target.write_bytes(header + entries + payload)
    print(f"wrote {target} ({target.stat().st_size} bytes, sizes {', '.join(str(s) for s in SIZES)})")


if __name__ == "__main__":
    main()
