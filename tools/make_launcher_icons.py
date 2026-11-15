#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
# See licenses/MPL-2.0.txt for the full license.
"""Draw the PalmSyncthing launcher and About bitmap families."""

from pathlib import Path
import math
import struct
import sys

# Indexed colors in the BMP; PilRC maps them to the Palm system palette.
COLORS = [
    (255, 0, 255),       # transparent key
    (0, 51, 102),        # edge
    (0, 102, 153),       # bottom bevel
    (0, 153, 204),       # face
    (51, 204, 255),      # top bevel
    (255, 255, 255),     # linked nodes
]


def distance_to_link(x, y, start, end):
    ax, ay = start
    bx, by = end
    dx, dy = bx - ax, by - ay
    t = max(0, min(1, ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy)))
    return math.hypot(x - ax - dx * t, y - ay - dy * t)


def artwork(width, height, scale, small):
    # The four linked nodes and ring are based on the Syncthing logo:
    # https://github.com/syncthing/syncthing/blob/v2.1.7/assets/logo-only.svg
    # The small icon omits the inner ring to give the four nodes room.
    center, radius = ((7.5, 4.5), 4.4) if small else ((11, 11), 10.45)
    nodes = ([(7.9, 4.55), (4.55, 5.2), (9.95, 2.5), (9.15, 6.65)] if small
             else [(11.95, 11.95), (4.45, 12.05), (17.15, 7.0), (15.65, 16.35)])
    pixels = []
    for row in range(height):
        y = (row + 0.5) / scale
        line = []
        for col in range(width):
            x = (col + 0.5) / scale
            cx, cy = center
            r = math.hypot(x - cx, y - cy)
            if r > radius:
                color = 0
            elif r >= radius - 0.9:
                color = 1
            elif r >= radius - 1.75 and y < cy:
                color = 4
            elif y > cy + radius * 0.48:
                color = 2
            else:
                color = 3
            if r <= radius - 0.65 and (
                (not small and abs(r - 7.3) < 0.62)
                or any(math.hypot(x - nx, y - ny) <= (0.77 if small else 1.55) for nx, ny in nodes)
                or any(distance_to_link(x, y, nodes[0], node) <= (0.48 if small else 0.67)
                       for node in nodes[1:])
            ):
                color = 5
            line.append(color)
        pixels.append(line)
    return pixels


def write_bitmap(path, rows, mono):
    width, height = len(rows[0]), len(rows)
    table = [(255, 255, 255), (0, 0, 0)] if mono else COLORS
    offset = 14 + 40 + 4 * len(table)
    body = bytearray()
    for row in reversed(rows):
        if mono:
            line = bytearray((width + 7) // 8)
            for x, color in enumerate(row):
                if 0 < color < 5:
                    line[x // 8] |= 0x80 >> (x % 8)
        else:
            line = bytearray(row)
        body.extend(line)
        body.extend(bytes(-len(line) % 4))
    header = struct.pack('<2sIHHI', b'BM', offset + len(body), 0, 0, offset)
    info = struct.pack('<IiiHHIIiiII', 40, width, height, 1, 1 if mono else 8,
                       0, len(body), 0, 0, len(table), 0)
    palette = b''.join(bytes((b, g, r, 0)) for r, g, b in table)
    path.write_bytes(header + info + palette + body)


def main(output):
    for name, width, height, zoom in [
        ('launcher', 22, 22, 1), ('launcher-small', 15, 9, 1), ('about', 44, 44, 2),
    ]:
        for scale in (1, 2):
            rows = artwork(width * scale, height * scale, scale * zoom, name.endswith('small'))
            write_bitmap(output / f'{name}-color-{scale}x.bmp', rows, False)
            write_bitmap(output / f'{name}-mono-{scale}x.bmp', rows, True)


if __name__ == '__main__':
    main(Path(sys.argv[1]))
