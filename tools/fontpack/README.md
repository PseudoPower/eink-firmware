# .fontpack packaging

[中文](README_zn.md) | **English**

Packages multiple font sizes/bpp variants as EFNT for SD lookup or mapped `font_data`. See [epdfont](../epdfont/README.md) for single-size `.ef` conversion and [font extensions](../../docs/ui-font-extension.md) for installation.

## Default Open-License Composition

The default firmware fontpack (`main/assets/fonts/font.fontpack`) is built exclusively from open-licensed fonts stored in `tools/ttf-fonts/`:

| Layer | Variants | Source Font | License |
|---|---|---|---|
| Base CJK / ASCII / Punctuation | `25:2`, `30:2`, `30:4` | `tools/ttf-fonts/霞鹜臻楷.ttf` (LXGW ZhenKai), codepoints from `tools/epdfont/XiaWuZhenKai/xiawuzhenkai_25_2.ef` | SIL OFL-1.1 (`LICENSES/OFL-1.1.txt`) |
| Emoji | `30:2` | `tools/ttf-fonts/Noto_Emoji/static/NotoEmoji-Regular.ttf` | SIL OFL-1.1 (`LICENSES/OFL-1.1.txt`) |
| Math | `18:2`, `28:2`, `36:2` | `tools/ttf-fonts/LatinModernMath/latinmodern-math.otf` (`charset_math.txt`) | GUST Font License |

## Environment and build

Requires Python, FreeType and `requirements.txt`. Run these Bash commands in this directory:

```sh
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
./build_ofl_mixed.sh
```

The script builds `fonts/OFL-Mixed/fonts_ofl_25_30.fontpack` and copies it to `main/assets/fonts/font.fontpack`.

## Custom packages

```sh
.venv/bin/python build_fontpack.py \
  --ttf '<source-font.ttf>' --from-ef '<template.ef>' \
  --variants 25:2,30:2,30:4 -o '<output.fontpack>' --verify
```

`--variant-map` assigns fonts per size/bpp; `--sizes` and `--bpps` generate combinations. Codepoints can come from `.ef`, `--chars-file` or `--intervals`. Add Emoji/Math through their merge scripts. Do not overwrite the default product package with one lacking required glyphs. Each script documents full arguments in `--help`.

## EFNT format

```text
Header 32B: magic="EFNT" | version:u16 | flags:u16 | total_items:u32
            index_offset:u64 | data_offset:u64 | reserved:u32
Index 16B: key:u64=(unicode<<32)|(size<<16)|bpp
           data_offset:u32 | data_size:u16 | reserved:u16
Data: width:u16 | height:u16 | x_offset:i16 | y_offset:i16 | advance:u16 | bitmap[]
```

Indexes are sorted by key. Bitmaps are MSB-first, tightly packed without row padding. See [font_loader.h](esp32/font_loader.h), [font_loader.c](esp32/font_loader.c) and [example_usage.c](esp32/example_usage.c).

## Installation and limits

SD packages use the product fonts directory; Flash packages use `font_data`. Flashing replaces the original font set: back up, check model, partition and capacity, and follow [partition documentation](../../partitions/README.md). `flash_fontpack.sh` defaults to `main/assets/fonts/font.fontpack` and is run only when flashing is intended.

For missing glyphs, match unicode/size/bpp to the stored key. Create missing `.ef` templates with epdfont. For oversized files, reduce codepoints/variants rather than exceeding partition capacity or merely raising buffers. Original font licenses still govern distribution (see root `THIRD_PARTY_LICENSES.md`).
