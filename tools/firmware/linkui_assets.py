#!/usr/bin/env python3
"""Create a small EFNT UI subset and read-only LVGL assets in the build directory."""

from pathlib import Path
import re
import shutil
from struct import Struct
import sys
from tempfile import TemporaryDirectory

HEADER = Struct("<4sHHIQQI")
ENTRY = Struct("<QIHH")
LITERAL = re.compile(r'"(?:[^"\\\n]|\\.)*"')


def subset(font, sources):
    codes = set(range(32, 127)) | {9, ord("中"), ord("国"), 0x3000, 0xfffd}
    for path in sources:
        for literal in LITERAL.findall(path.read_text(encoding="utf-8")):
            codes.update(map(ord, literal))
    magic, version, flags, count, index, data, reserved = HEADER.unpack_from(font)
    if (magic, version, flags) != (b"EFNT", 1, 0) or index + count * ENTRY.size > data:
        raise ValueError("Invalid fontpack")
    selected = []
    for i in range(count):
        key, offset, length, extra = ENTRY.unpack_from(font, index + i * ENTRY.size)
        if key >> 32 in codes and key & 0xffffffff in ((25 << 16) | 2, (30 << 16) | 2):
            if offset < data or offset + length > len(font) or not length:
                raise ValueError("Invalid glyph")
            selected.append((key, font[offset:offset + length], extra))
    if not selected:
        raise ValueError("No UI glyphs")
    base = HEADER.size + len(selected) * ENTRY.size
    result = bytearray(HEADER.pack(magic, version, flags, len(selected), HEADER.size, base, reserved))
    payload = bytearray()
    for key, bitmap, extra in selected:
        result += ENTRY.pack(key, base + len(payload), len(bitmap), extra)
        payload += bitmap
    return result + payload


def icons(device, out):
    from spiffs_assets_gen import convert_image_to_simg

    payload = bytearray()
    entries = []
    # The IDF converter writes temporary numbered PNGs beside each input.
    with TemporaryDirectory(dir=out) as tmp:
        for src in sorted(device.iterdir()):
            if src.suffix not in (".png", ".a2i1"):
                continue
            img = src
            if src.suffix == ".png":
                copy = Path(tmp) / src.name
                shutil.copyfile(src, copy)
                convert_image_to_simg(str(copy), "16")
                img = copy.with_suffix(".spng")
            b = img.read_bytes()
            if not b or not re.fullmatch(r'[\w.-]+', img.name):
                raise ValueError(img.name)
            payload.extend(bytes(-len(payload) % 4))
            entries.append(f'    {{"{img.name}", {len(payload)}, {len(b)}}},\n')
            payload.extend(b)
    if not entries:
        raise ValueError("No device assets")
    (out / "linkui_icons.bin").write_bytes(payload)
    (out / "linkui_icons.inc").write_text("".join(entries), encoding="utf-8")


def main():
    root, converter, device, font, out = map(Path, sys.argv[1:])
    sys.path.insert(0, str(converter))
    out.mkdir(parents=True, exist_ok=True)
    sources = (p for p in (root / "main").rglob("*") if p.suffix in (".c", ".cc", ".cpp", ".h", ".hpp"))
    (out / "linkui_font.bin").write_bytes(subset(font.read_bytes(), sources))
    icons(device, out)


if __name__ == "__main__":
    main()
