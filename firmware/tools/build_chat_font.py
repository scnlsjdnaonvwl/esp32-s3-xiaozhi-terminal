"""Convert the supplied open-source WenQuanYi BDF to a sorted 12x14 bitmap table."""
from pathlib import Path
import struct

ROOT = Path(__file__).resolve().parents[1]
source = ROOT / "fonts/source/wenquanyi_9pt.bdf"
glyphs = {}
lines = [line.strip() for line in source.read_text(encoding="utf-8").splitlines()]
i = 0
while i < len(lines):
    if not lines[i].startswith("STARTCHAR"):
        i += 1
        continue
    code = -1
    advance = 12
    box = (0, 0, 0, 0)
    bitmap = []
    while lines[i] != "ENDCHAR":
        line = lines[i]
        if line.startswith("ENCODING "): code = int(line.split()[1])
        elif line.startswith("DWIDTH "): advance = int(line.split()[1])
        elif line.startswith("BBX "): box = tuple(map(int, line.split()[1:]))
        elif line == "BITMAP":
            i += 1
            while lines[i] != "ENDCHAR":
                bitmap.append(lines[i])
                i += 1
            break
        i += 1
    i += 1
    keep = (32 <= code <= 255 or 0x2000 <= code <= 0x26ff or
            0x3000 <= code <= 0x303f or 0x4e00 <= code <= 0x9fff or
            0xff00 <= code <= 0xffef)
    if not keep: continue
    w, h, xoff, yoff = box
    rows = [0] * 14
    top = 12 - (yoff + h)
    for dy, row in enumerate(bitmap):
        bits = int(row, 16)
        bit_count = len(row) * 4
        y = top + dy
        if not 0 <= y < 14: continue
        for dx in range(w):
            x = xoff + dx
            if 0 <= x < 12 and bits & (1 << (bit_count - 1 - dx)):
                rows[y] |= 1 << (15 - x)
    glyphs[code] = struct.pack("<HBB14H", code, min(12, max(1, advance)), 0, *rows)
out = ROOT / "main/wqy12.bin"
out.write_bytes(b"WQ14" + struct.pack("<I", len(glyphs)) + b"".join(glyphs[c] for c in sorted(glyphs)))
print("font glyphs:", len(glyphs), "bytes:", out.stat().st_size)
