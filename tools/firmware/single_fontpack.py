#!/usr/bin/env python3
"""Generate the trimmed base EFNT fontpack for 470-reader-single's 1088 KiB font_data partition.

Keeps:
- All 18/28/36@2 math & clock glyphs
- All UI string literals from main/ at 25@2 and 30@2
- All 3,755 GB2312 Level-1 common Simplified Chinese characters + CJK punctuation at 30@2
"""

from pathlib import Path
import re
from struct import Struct
import sys

HEADER = Struct("<4sHHIQQI")
ENTRY = Struct("<QIHH")
LITERAL = re.compile(r'"(?:[^"\\\n]|\\.)*"')
MAX_BYTES = 1088 * 1024


def gb2312_level1():
    codes = set()
    for b1 in range(0xB0, 0xD8):
        for b2 in range(0xA1, 0xFF):
            try:
                ch = bytes([b1, b2]).decode("gb2312")
                if len(ch) == 1:
                    codes.add(ord(ch))
            except UnicodeDecodeError:
                pass
    return codes


def build_single_fontpack(root: Path, src_font: Path, out_font: Path) -> tuple[int, int]:
    font = src_font.read_bytes()
    ui_codes = set(range(32, 127)) | {9, ord("中"), ord("国"), 0x3000, 0xFFFD}
    scan_roots = [
        root / "main",
        root / "external/ibreader/libs/ui_lvgl",
        root / "external/weread-app/src",
    ]
    for scan_dir in scan_roots:
        if not scan_dir.is_dir():
            continue
        for path in scan_dir.rglob("*"):
            if path.suffix in (".c", ".cc", ".cpp", ".h", ".hpp"):
                for literal in LITERAL.findall(path.read_text(encoding="utf-8", errors="ignore")):
                    ui_codes.update(map(ord, literal))
    common_30 = gb2312_level1() | set(range(0x2000, 0x206F)) | set(range(0x3000, 0x303F)) | set(range(0xFF00, 0xFFEF))

    magic, version, flags, count, index, data, reserved = HEADER.unpack_from(font)
    if (magic, version, flags) != (b"EFNT", 1, 0) or index + count * ENTRY.size > data:
        raise ValueError("Invalid source fontpack")

    selected = []
    for i in range(count):
        key, offset, length, extra = ENTRY.unpack_from(font, index + i * ENTRY.size)
        cp = key >> 32
        size = (key >> 16) & 0xFFFF
        bpp = key & 0xFFFF
        keep = (
            (size, bpp) in ((18, 2), (28, 2), (36, 2))
            or (cp in ui_codes and (size, bpp) in ((25, 2), (30, 2)))
            or (cp in common_30 and (size, bpp) == (30, 2))
        )
        if not keep:
            continue
        if offset < data or offset + length > len(font) or not length:
            raise ValueError("Invalid glyph bounds in source fontpack")
        selected.append((key, font[offset:offset + length], extra))

    if not selected:
        raise ValueError("No glyphs selected")

    base = HEADER.size + len(selected) * ENTRY.size
    result = bytearray(HEADER.pack(magic, version, flags, len(selected), HEADER.size, base, reserved))
    payload = bytearray()
    for key, bitmap, extra in selected:
        result += ENTRY.pack(key, base + len(payload), len(bitmap), extra)
        payload += bitmap
    output = bytes(result + payload)
    if len(output) > MAX_BYTES:
        raise ValueError(f"Trimmed fontpack ({len(output):,} bytes) exceeds {MAX_BYTES:,} bytes")

    out_font.parent.mkdir(parents=True, exist_ok=True)
    if not out_font.exists() or out_font.read_bytes() != output:
        tmp = out_font.with_suffix(".tmp")
        tmp.write_bytes(output)
        tmp.replace(out_font)
    return len(selected), len(output)


def main():
    if len(sys.argv) != 4:
        raise SystemExit(f"Usage: {sys.argv[0]} <repo_root> <src_fontpack> <out_fontpack>")
    root, src, out = map(Path, sys.argv[1:4])
    glyphs, size = build_single_fontpack(root, src, out)
    print(f"single_fontpack: {glyphs} glyphs, {size:,} bytes ({size / 1024:.1f} KiB) -> {out}")


if __name__ == "__main__":
    main()
