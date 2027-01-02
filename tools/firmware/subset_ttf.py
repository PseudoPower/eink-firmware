#!/usr/bin/env python3
"""Pure-Python TrueType (.ttf) subsetter & MRFONT1 ROM partition packer for 470-reader-single.

Supports:
- Subsetting TrueType (`glyf`/`loca`) fonts (including composite glyphs) to fit the 10 MiB user_font partition
- Optional stripping of TrueType bytecode hinting instructions (--strip-hinting) to save ~1 MiB cleanly
- Optional packing into an MRFONT1 binary ready for direct flashing at 0x600000 (--rom-out)
"""

import argparse
from pathlib import Path
import re
import struct
import sys
import zlib

HEADER_SIZE = 4096
MAGIC = b"MRFONT1\x00"
USER_FONT_CAPACITY = 10 * 1024 * 1024 - HEADER_SIZE


def pad4(data: bytes) -> bytes:
    rem = len(data) & 3
    return data if rem == 0 else data + b"\x00" * (4 - rem)


def sfnt_checksum(data: bytes) -> int:
    padded = pad4(data)
    words = struct.unpack(f">{len(padded) // 4}I", padded)
    return sum(words) & 0xFFFFFFFF


def common_symbols() -> set[int]:
    cps = set()
    for a, b in (
        (0x0020, 0x007E),  # ASCII
        (0x00A0, 0x024F),  # Latin-1 & Extended
        (0x0250, 0x02AF),  # IPA, for the phonetics of a dictionary
        (0x0370, 0x03FF),  # Greek
        (0x2000, 0x206F),  # General Punctuation
        (0x2100, 0x21FF),  # Letterlike, Number Forms, Arrows
        (0x2460, 0x24FF),  # Enclosed Alphanumerics
        (0x2500, 0x25FF),  # Box Drawing & Geometric Shapes
        (0x2600, 0x26FF),  # Misc Symbols
        (0x3000, 0x303F),  # CJK Symbols & Punctuation
        (0x3040, 0x30FF),  # Hiragana & Katakana
        (0x3200, 0x32FF),  # Enclosed CJK
        (0xFE10, 0xFE6F),  # Vertical & Small Forms
        (0xFF00, 0xFFEF),  # Halfwidth & Fullwidth Forms
    ):
        cps.update(range(a, b + 1))
    return cps


def codec_charset(encoding: str, r1, r2) -> set[int]:
    cps = set()
    for b1 in r1:
        for b2 in r2:
            try:
                ch = bytes([b1, b2]).decode(encoding)
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass
    return cps


def preset_codepoints(name: str) -> set[int]:
    syms = common_symbols()
    gb2312 = codec_charset("gb2312", range(0xA1, 0xF8), range(0xA1, 0xFF))
    if name == "gb2312":
        return gb2312 | syms
    if name == "symbols":  # no Chinese characters; for an interface, together with --chars-from
        return syms
    if name == "gb2312-level1":  # the 3755 characters in everyday use
        return codec_charset("gb2312", range(0xB0, 0xD8), range(0xA1, 0xFF)) | syms
    if name == "gb2312-big5":
        big5 = codec_charset("big5", range(0xA1, 0xFA), list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)))
        return gb2312 | big5 | syms
    if name == "basic-cjk":
        return set(range(0x4E00, 0x9FFF + 1)) | syms
    raise ValueError(f"Unknown preset: {name}")


def parse_cmap(data: bytes, cmap_off: int) -> dict[int, int]:
    sub_count = struct.unpack_from(">H", data, cmap_off + 2)[0]
    best_fmt12 = {}
    best_fmt4 = {}
    for i in range(sub_count):
        pid, eid, sub_off = struct.unpack_from(">HHI", data, cmap_off + 4 + i * 8)
        # Only accept Unicode subtables (platform 0 = Unicode, platform 3 eid 1/10 = Windows Unicode)
        if not (pid == 0 or (pid == 3 and eid in (1, 10))):
            continue
        off = cmap_off + sub_off
        fmt = struct.unpack_from(">H", data, off)[0]
        if fmt == 4:
            cur = {}
            seg_count = struct.unpack_from(">H", data, off + 6)[0] // 2
            end_codes = struct.unpack_from(f">{seg_count}H", data, off + 14)
            start_codes = struct.unpack_from(f">{seg_count}H", data, off + 16 + 2 * seg_count)
            id_deltas = struct.unpack_from(f">{seg_count}h", data, off + 16 + 4 * seg_count)
            range_base = off + 16 + 6 * seg_count
            id_ranges = struct.unpack_from(f">{seg_count}H", data, range_base)
            for s_idx in range(seg_count):
                s, e, d, r = start_codes[s_idx], end_codes[s_idx], id_deltas[s_idx], id_ranges[s_idx]
                if s == 0xFFFF:
                    continue
                for cp in range(s, e + 1):
                    if r == 0:
                        gid = (cp + d) & 0xFFFF
                    else:
                        loc = range_base + s_idx * 2 + r + (cp - s) * 2
                        gid = struct.unpack_from(">H", data, loc)[0]
                        if gid:
                            gid = (gid + d) & 0xFFFF
                    if gid:
                        cur[cp] = gid
            if len(cur) > len(best_fmt4):
                best_fmt4 = cur
        elif fmt == 12:
            cur = {}
            n_groups = struct.unpack_from(">I", data, off + 12)[0]
            for g in range(n_groups):
                s, e, start_gid = struct.unpack_from(">III", data, off + 16 + g * 12)
                for cp in range(s, e + 1):
                    cur[cp] = start_gid + (cp - s)
            if len(cur) > len(best_fmt12):
                best_fmt12 = cur
    return best_fmt12 if best_fmt12 else best_fmt4


def strip_simple_glyph_hinting(gdata: bytes) -> bytes:
    if len(gdata) < 10:
        return gdata
    n_contours = struct.unpack_from(">h", gdata, 0)[0]
    if n_contours <= 0:
        return gdata
    inst_off = 10 + 2 * n_contours
    if inst_off + 2 > len(gdata):
        return gdata
    inst_len = struct.unpack_from(">H", gdata, inst_off)[0]
    if inst_len == 0 or inst_off + 2 + inst_len > len(gdata):
        return gdata
    return gdata[:inst_off] + b"\x00\x00" + gdata[inst_off + 2 + inst_len:]


def remap_composite_glyph(gdata: bytes, old_to_new: dict[int, int]) -> bytes:
    out = bytearray(gdata)
    cur = 10
    while cur + 4 <= len(out):
        flags, comp_gid = struct.unpack_from(">HH", out, cur)
        struct.pack_into(">H", out, cur + 2, old_to_new[comp_gid])
        cur += 4
        cur += 4 if (flags & 1) else 2
        if flags & 8:
            cur += 2
        elif flags & 64:
            cur += 4
        elif flags & 128:
            cur += 8
        if not (flags & 32):
            break
    return bytes(out)


def build_cmap_table(cp_to_new_gid: dict[int, int]) -> bytes:
    # Build Unicode BMP Format 4 + Full Unicode Format 12 subtables
    bmp = sorted((cp, gid) for cp, gid in cp_to_new_gid.items() if cp <= 0xFFFF)
    # Build segments where consecutive codepoints have consecutive gids (delta encoding)
    segs = []
    for cp, gid in bmp:
        if segs and cp == segs[-1][1] + 1 and gid == segs[-1][2] + (cp - segs[-1][0]):
            segs[-1][1] = cp
        else:
            segs.append([cp, cp, gid])
    segs.append([0xFFFF, 0xFFFF, 0])

    seg_count = len(segs)
    seg_count_x2 = seg_count * 2
    entry_selector = 0
    search_range = 1
    while search_range * 2 <= seg_count:
        search_range *= 2
        entry_selector += 1
    search_range *= 2
    range_shift = seg_count_x2 - search_range

    end_codes = b"".join(struct.pack(">H", e) for _, e, _ in segs)
    start_codes = b"".join(struct.pack(">H", s) for s, _, _ in segs)
    id_deltas = b"".join(struct.pack(">H", ((g - s) & 0xFFFF) if s != 0xFFFF else 1) for s, _, g in segs)
    id_ranges = b"\x00\x00" * seg_count
    fmt4_len = 14 + len(end_codes) + 2 + len(start_codes) + len(id_deltas) + len(id_ranges)
    fmt4 = (
        struct.pack(">HHHHHHH", 4, fmt4_len, 0, seg_count_x2, search_range, entry_selector, range_shift)
        + end_codes + b"\x00\x00" + start_codes + id_deltas + id_ranges
    )

    # Format 12 for full Unicode support
    all_cps = sorted(cp_to_new_gid.items())
    groups = []
    for cp, gid in all_cps:
        if groups and cp == groups[-1][1] + 1 and gid == groups[-1][2] + (cp - groups[-1][0]):
            groups[-1][1] = cp
        else:
            groups.append([cp, cp, gid])
    fmt12_body = b"".join(struct.pack(">III", s, e, g) for s, e, g in groups)
    fmt12 = struct.pack(">HHIII", 12, 0, 16 + len(fmt12_body), 0, len(groups)) + fmt12_body

    # Header: 2 encoding records: (3, 1 -> fmt4), (3, 10 -> fmt12)
    off4 = 4 + 2 * 8
    off12 = off4 + len(fmt4)
    return (
        struct.pack(">HH", 0, 2)
        + struct.pack(">HHI", 3, 1, off4)
        + struct.pack(">HHI", 3, 10, off12)
        + fmt4
        + fmt12
    )


def subset_ttf(src_data: bytes, keep_cps: set[int], strip_hinting: bool = True) -> tuple[bytes, int, int]:
    sfnt_ver = src_data[:4]
    if sfnt_ver not in (b"\x00\x01\x00\x00", b"true"):
        raise ValueError("Pure-Python subsetter currently supports TrueType (.ttf with glyf/loca) fonts only")
    num_tables = struct.unpack_from(">H", src_data, 4)[0]
    tables = {}
    for i in range(num_tables):
        tag, _, off, length = struct.unpack_from(">4sIII", src_data, 12 + i * 16)
        tables[tag.decode("latin1")] = src_data[off:off + length]
    for req in ("head", "hhea", "hmtx", "maxp", "loca", "glyf", "cmap", "name"):
        if req not in tables:
            raise ValueError(f"Missing required TTF table: {req}")

    maxp = bytearray(tables["maxp"])
    old_num_glyphs = struct.unpack_from(">H", maxp, 4)[0]
    head = bytearray(tables["head"])
    loca_fmt = struct.unpack_from(">h", head, 50)[0]
    loca_raw = tables["loca"]
    offsets = (
        [v * 2 for v in struct.unpack_from(f">{old_num_glyphs + 1}H", loca_raw, 0)]
        if loca_fmt == 0
        else list(struct.unpack_from(f">{old_num_glyphs + 1}I", loca_raw, 0))
    )
    glyf_raw = tables["glyf"]

    # Map codepoints -> old gids and collect composite closure
    cmap_off = struct.unpack_from(">I", src_data, 12 + [struct.unpack_from(">4s", src_data, 12 + i * 16)[0] for i in range(num_tables)].index(b"cmap") * 16 + 8)[0]
    old_cmap = parse_cmap(src_data, cmap_off)
    needed_gids = {0}
    kept_cps = {}
    for cp in keep_cps:
        gid = old_cmap.get(cp)
        if gid is not None and gid < old_num_glyphs:
            kept_cps[cp] = gid
            needed_gids.add(gid)

    stack = list(needed_gids)
    while stack:
        gid = stack.pop()
        start, end = offsets[gid], offsets[gid + 1]
        if end - start < 10:
            continue
        n_contours = struct.unpack_from(">h", glyf_raw, start)[0]
        if n_contours >= 0:
            continue
        cur = start + 10
        while cur + 4 <= end:
            flags, comp_gid = struct.unpack_from(">HH", glyf_raw, cur)
            cur += 4
            if comp_gid < old_num_glyphs and comp_gid not in needed_gids:
                needed_gids.add(comp_gid)
                stack.append(comp_gid)
            cur += 4 if (flags & 1) else 2
            if flags & 8:
                cur += 2
            elif flags & 64:
                cur += 4
            elif flags & 128:
                cur += 8
            if not (flags & 32):
                break

    # Order new GIDs by sorted Unicode codepoint so cmap Format 4 & 12 compress into minimal contiguous runs
    ordered_gids = [0]
    seen_ordered = {0}
    for cp in sorted(kept_cps):
        gid = kept_cps[cp]
        if gid not in seen_ordered:
            seen_ordered.add(gid)
            ordered_gids.append(gid)
    for gid in sorted(needed_gids):
        if gid not in seen_ordered:
            seen_ordered.add(gid)
            ordered_gids.append(gid)
    old_to_new = {old: new for new, old in enumerate(ordered_gids)}
    new_num_glyphs = len(ordered_gids)

    # Rebuild glyf & loca (long 32-bit offsets)
    new_glyf = bytearray()
    new_offsets = []
    for old_gid in ordered_gids:
        new_offsets.append(len(new_glyf))
        gdata = glyf_raw[offsets[old_gid]:offsets[old_gid + 1]]
        if len(gdata) >= 10:
            n_contours = struct.unpack_from(">h", gdata, 0)[0]
            if n_contours < 0:
                gdata = remap_composite_glyph(gdata, old_to_new)
            elif strip_hinting:
                gdata = strip_simple_glyph_hinting(gdata)
        new_glyf.extend(pad4(gdata))
    new_offsets.append(len(new_glyf))
    new_loca = struct.pack(f">{len(new_offsets)}I", *new_offsets)

    # Rebuild hmtx & hhea
    hhea = bytearray(tables["hhea"])
    old_num_hmetrics = struct.unpack_from(">H", hhea, 34)[0]
    old_hmtx = tables["hmtx"]
    last_adv = struct.unpack_from(">H", old_hmtx, (old_num_hmetrics - 1) * 4)[0]
    new_hmtx = bytearray()
    for old_gid in ordered_gids:
        if old_gid < old_num_hmetrics:
            adv, lsb = struct.unpack_from(">Hh", old_hmtx, old_gid * 4)
        else:
            adv = last_adv
            lsb_off = old_num_hmetrics * 4 + (old_gid - old_num_hmetrics) * 2
            lsb = struct.unpack_from(">h", old_hmtx, lsb_off)[0] if lsb_off + 2 <= len(old_hmtx) else 0
        new_hmtx.extend(struct.pack(">Hh", adv, lsb))
    struct.pack_into(">H", hhea, 34, new_num_glyphs)

    # Update maxp & head
    struct.pack_into(">H", maxp, 4, new_num_glyphs)
    struct.pack_into(">h", head, 50, 1)  # indexToLocFormat = 1 (32-bit)
    struct.pack_into(">I", head, 8, 0)   # checkSumAdjustment zeroed before checksum

    # Minimal post v3.0 (no glyph names)
    new_post = struct.pack(">IiiHIIII", 0x00030000, 0, 0, 0, 0, 0, 0, 0)
    if "post" in tables and len(tables["post"]) >= 32:
        p = bytearray(tables["post"][:32])
        struct.pack_into(">I", p, 0, 0x00030000)
        new_post = bytes(p)

    new_cmap = build_cmap_table({cp: old_to_new[gid] for cp, gid in kept_cps.items()})

    out_tables = {
        "cmap": new_cmap,
        "glyf": bytes(new_glyf),
        "head": bytes(head),
        "hhea": bytes(hhea),
        "hmtx": bytes(new_hmtx),
        "loca": new_loca,
        "maxp": bytes(maxp),
        "name": tables["name"],
        "post": new_post,
    }
    if "OS/2" in tables:
        out_tables["OS/2"] = tables["OS/2"]
    if not strip_hinting:
        for opt in ("cvt ", "fpgm", "prep", "gasp"):
            if opt in tables:
                out_tables[opt] = tables[opt]

    # Assemble SFNT container
    tags = sorted(out_tables.keys())
    n = len(tags)
    entry_sel = 0
    search_r = 1
    while search_r * 2 <= n:
        search_r *= 2
        entry_sel += 1
    search_r *= 16
    range_shift = n * 16 - search_r

    header = struct.pack(">4sHHHH", sfnt_ver, n, search_r, entry_sel, range_shift)
    offset = 12 + n * 16
    directory = bytearray()
    body = bytearray()
    head_offset = 0
    for tag in tags:
        tdata = out_tables[tag]
        if tag == "head":
            head_offset = offset
        directory.extend(struct.pack(">4sIII", tag.encode("latin1"), sfnt_checksum(tdata), offset, len(tdata)))
        padded = pad4(tdata)
        body.extend(padded)
        offset += len(padded)

    assembled = bytearray(header + directory + body)
    adj = (0xB1B0AFBA - sfnt_checksum(bytes(assembled))) & 0xFFFFFFFF
    struct.pack_into(">I", assembled, head_offset + 8, adj)
    return bytes(assembled), len(kept_cps), new_num_glyphs


def pack_rom_font(ttf_bytes: bytes, filename: str) -> bytes:
    if len(ttf_bytes) > USER_FONT_CAPACITY:
        raise ValueError(f"Font size {len(ttf_bytes):,} exceeds 10 MiB user_font payload limit ({USER_FONT_CAPACITY:,})")
    stem = Path(filename).stem or "ROM字体"
    fname_b = filename.encode("utf-8")[:255]
    stem_b = stem.encode("utf-8")[:127]
    payload_crc = zlib.crc32(ttf_bytes) & 0xFFFFFFFF
    hdr = bytearray(HEADER_SIZE)
    hdr[0:8] = MAGIC
    struct.pack_into("<I", hdr, 8, 1)  # version
    struct.pack_into("<IIII", hdr, 16, HEADER_SIZE, len(ttf_bytes), payload_crc, 1)
    hdr[32:32 + len(fname_b)] = fname_b
    hdr[288:288 + len(stem_b)] = stem_b
    hdr_crc = zlib.crc32(hdr[16:]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 12, hdr_crc)
    return bytes(hdr) + ttf_bytes


def text_in(source: str) -> set[int]:
    """What the string literals of a C, C++ or JSON file show, comments left out."""
    tokens = re.findall(r'//[^\n]*|/\*.*?\*/|\'(?:[^\'\\\n]|\\.)*\'|"(?:[^"\\\n]|\\.)*"', source, re.DOTALL)
    return {ord(c) for t in tokens if t[0] == '"' for c in t if ord(c) > 0x7F}


def report_missing(font: bytes, paths: list[Path]) -> bool:
    """Name every file with text that the font cannot show."""
    tables = (struct.unpack_from(">4sIII", font, 12 + 16 * i) for i in range(struct.unpack_from(">H", font, 4)[0]))
    has = set(parse_cmap(font, next(offset for tag, _, offset, _ in tables if tag == b"cmap")))
    missing = {path: text_in(path.read_text(encoding="utf-8")) - has for path in paths}
    for path, cps in missing.items():
        if cps:
            print(f"{path}: not in the font: " + " ".join(f"{chr(c)} (U+{c:04X})" for c in sorted(cps)), file=sys.stderr)
    return any(missing.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="Input .ttf font file")
    parser.add_argument("-o", "--output", type=Path, help="Output subsetted .ttf path")
    parser.add_argument("--preset", choices=("symbols", "gb2312", "gb2312-level1", "gb2312-big5", "basic-cjk", "none"), default="gb2312-big5",
                        help="Character subset preset (default: gb2312-big5; use 'none' to only pack --rom-out)")
    parser.add_argument("--extra-chars", default="", help="Additional characters to include in the subset")
    parser.add_argument("--chars-from", type=Path, nargs="+", default=[], metavar="FILE",
                        help="Also include every character that occurs in these UTF-8 files, such as sources. "
                             "Fails if the font lacks one that a string in them has")
    parser.add_argument("--keep-hinting", action="store_true", help="Keep TrueType hinting instructions")
    parser.add_argument("--rom-out", type=Path, help="Also write an MRFONT1 image ready to flash at 0x600000")
    args = parser.parse_args()

    src = args.input.read_bytes()
    if args.preset == "none":
        result = src
        print(f"Pass-through {args.input.name}: {len(result):,} bytes ({len(result)/1048576:.2f} MiB)")
    else:
        cps = preset_codepoints(args.preset) | {ord(c) for c in args.extra_chars}
        for path in args.chars_from:
            cps |= {ord(c) for c in path.read_text(encoding="utf-8") if ord(c) > 0x7F}
        result, n_cps, n_gids = subset_ttf(src, cps, strip_hinting=not args.keep_hinting)
        if report_missing(result, args.chars_from):
            sys.exit(1)
        print(f"Subset {args.input.name} ({args.preset}, strip_hinting={not args.keep_hinting}): "
              f"{n_cps} codepoints, {n_gids} glyphs -> {len(result):,} bytes ({len(result)/1048576:.2f} MiB)")

    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(result)
        print(f"Wrote {args.output}")
    if args.rom_out:
        rom_name = (args.output.name if args.output else args.input.name)
        packed = pack_rom_font(result, rom_name)
        args.rom_out.parent.mkdir(parents=True, exist_ok=True)
        args.rom_out.write_bytes(packed)
        print(f"Wrote MRFONT1 ROM image {args.rom_out} ({len(packed):,} bytes)")


if __name__ == "__main__":
    main()
