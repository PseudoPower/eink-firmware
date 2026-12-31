# Third-Party Licenses and Compliance Notices

This repository (`eink-firmware`) is derived in part from `CloudZao/Metalio-E-INK4-Plus` (which builds on `78/xiaozhi-esp32`) under the root [LICENSE](LICENSE) (MIT). The root MIT license applies only to the original/first-party code licensed under it and **does not supersede** the individual licenses of the third-party components, libraries, drivers, and fonts listed below.

Full texts for copyleft and font licenses are stored verbatim in [`LICENSES/`](LICENSES/):
- [`LICENSES/LGPL-3.0.txt`](LICENSES/LGPL-3.0.txt) — GNU Lesser General Public License v3.0
- [`LICENSES/GPL-3.0.txt`](LICENSES/GPL-3.0.txt) — GNU General Public License v3.0
- [`LICENSES/OFL-1.1.txt`](LICENSES/OFL-1.1.txt) — SIL Open Font License 1.1

---

## 1. Display Driver (Copyleft Boundary — Scheme B)

| Component | Path | License | Notes & Obligations |
|---|---|---|---|
| **EPDiy** (`vroland/epdiy`) | `components/eink_bsp/drivers/display/epdiy/` | **LGPL-3.0** (`LICENSES/LGPL-3.0.txt`, `LICENSES/GPL-3.0.txt`) | Compiled **only** for parallel-panel boards (`metalio_eink4_plus` / 470); zero objects compiled for SPI SSD1677 boards (`397`, `397-lite`, `generic_s3_spi_epd`). Strictly isolated under **Scheme B (LGPL-3.0 §4d)**: `components/eink_bsp/CMakeLists.txt` forces `INTERPROCEDURAL_OPTIMIZATION FALSE` on `eink_bsp` and `-fno-lto` on all `drivers/display/epdiy/*.c` sources so `libeink_bsp.a` remains a relinkable non-LTO archive boundary even when app LTO is enabled. See [`components/eink_bsp/drivers/display/epdiy/README.md`](components/eink_bsp/drivers/display/epdiy/README.md) for modifications and relinking instructions. |
| **Custom Gray8 Waveforms** (`my_gray8_gc16.h`, `my_gray8_gl16.h`) | `components/eink_bsp/drivers/display/epdiy/waveforms/` | **Apache-2.0** | Copyright 2026 mindreset (`LICENSE.gray8`). |

---

## 2. Fonts and Typographic Assets

All Xiaomi `MiSans` source and derived font files have been removed from this repository. Embedded firmware fonts (`main/assets/fonts/font.fontpack` and `main/ui/common/drawing/font/font_digits_160_2.c`) are built exclusively from the open-licensed fonts below:

| Font | Path / Usage | License | Copyright / Notice |
|---|---|---|---|
| **LXGW ZhenKai (霞鹜臻楷)** | `tools/ttf-fonts/霞鹜臻楷.ttf`, `tools/epdfont/XiaWuZhenKai/`, `main/assets/fonts/font.fontpack` (`25:2`, `30:2`, `30:4`), `main/ui/common/drawing/font/font_digits_160_2.c` | **SIL OFL-1.1** (`LICENSES/OFL-1.1.txt`) | Open-source Chinese Kaiti typeface by LXGW (lxgw). Retains OFL-1.1 terms; font files may not be sold by themselves. |
| **Noto Emoji** | `tools/ttf-fonts/Noto_Emoji/`, `main/assets/fonts/font.fontpack` (`30:2`) | **SIL OFL-1.1** (`LICENSES/OFL-1.1.txt`, `tools/ttf-fonts/Noto_Emoji/OFL.txt`) | Copyright Google LLC. |
| **Latin Modern Math** | `tools/ttf-fonts/LatinModernMath/`, `main/assets/fonts/font.fontpack` (`18:2`, `28:2`, `36:2`) | **GUST Font License (GFL)** (`tools/ttf-fonts/LatinModernMath/GUST-FONT-LICENSE.txt`) | Copyright Bogusław Jackowski, Piotr Strzelczyk, and Janusz M. Nowacki (GUST). |
| **Font Awesome Free (icon subset)** | `main/ui/common/drawing/font/font_awesome_30_1.c` | **SIL OFL-1.1 / CC BY 4.0** | Embedded monochrome UI icon subset (`30px`, 1bpp). |

---

## 3. Font Rendering & Image Codec Libraries (Special Attribution / Scope)

| Component | Path | License | Notes & Obligations |
|---|---|---|---|
| **FreeType 2** (`espressif__freetype`) | `managed_components/espressif__freetype` | **FreeType License (FTL)** *(elected over GPLv2)* | Dual-licensed under FTL or GPLv2. This firmware explicitly selects **FTL** (`managed_components/espressif__freetype/freetype/docs/FTL.TXT`). Required attribution (also surfaced in device **Settings → About**): *"Portions of this software are copyright © The FreeType Project (www.freetype.org). All rights reserved."* |
| **esp_new_jpeg** (`espressif__esp_new_jpeg`) | `managed_components/espressif__esp_new_jpeg` | **ESPRESSIF MIT License** (`managed_components/espressif__esp_new_jpeg/LICENSE`) | Copyright (c) 2024 Espressif Systems (Shanghai) Co., Ltd. Permits commercial and closed-source use **exclusively on Espressif Systems chips** (compliant for ESP32-S3 / ESP32-S31; must be replaced if ported to non-Espressif silicon). |

---

## 4. Espressif & Apache-2.0 Components

The following components are licensed under **Apache License 2.0** (retain copyright notices, license text, and any upstream `NOTICE` files upon redistribution):

| Component | Path | Copyright / Upstream |
|---|---|---|
| **ESP-IDF (v6.1)** | `$IDF_PATH` | Espressif Systems (Shanghai) Co., Ltd. and contributors (`Apache-2.0`, with standard IDF bundled subcomponents documented in `$IDF_PATH/LICENSE`) |
| **SSD1677 SPI EPD Driver** | `components/eink_bsp/drivers/display/ssd1677/` | Apache-2.0 / MIT |
| **esp_lvgl_port** | `components/esp_lvgl_port/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_lvgl_adapter** | `managed_components/espressif__esp_lvgl_adapter/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_lv_decoder** | `managed_components/espressif__esp_lv_decoder/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_lv_fs** | `managed_components/espressif__esp_lv_fs/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_mmap_assets** | `managed_components/espressif__esp_mmap_assets/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_tinyusb** | `managed_components/espressif__esp_tinyusb/` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_io_expander** & **tca95xx_16bit** | `managed_components/espressif__esp_io_expander*` | Espressif Systems (`Apache-2.0`) |
| **espressif__esp_lcd_touch** & **cst816s** | `managed_components/espressif__esp_lcd_touch*` | Espressif Systems (`Apache-2.0`) |
| **espressif__button**, **espressif__knob**, **espressif__cmake_utilities** | `managed_components/espressif__{button,knob,cmake_utilities}` | Espressif Systems (`Apache-2.0`) |

---

## 5. Permissive Libraries (MIT / zlib / libpng)

| Component | Path | License | Notes |
|---|---|---|---|
| **LVGL** (`lvgl__lvgl`) | `managed_components/lvgl__lvgl/` | **MIT** | Optional `CONFIG_LV_USE_FS_FROGFS` (MPL-2.0) and `CONFIG_LV_USE_DRAW_VG_LITE` (GPL) are **explicitly disabled** and verified off by `tools/firmware/verify_470.py` and `tools/firmware/verify_single.py`. |
| **TinyUSB** (`espressif__tinyusb`) | `managed_components/espressif__tinyusb/` | **MIT** | Copyright Ha Thach (tinyusb.org). |
| **cJSON** (`espressif__cjson`) | `managed_components/espressif__cjson/` | **MIT** | Copyright Dave Gamble and cJSON contributors. |
| **QOI** (`espressif__qoi`) | `managed_components/espressif__qoi/` | **MIT** | Copyright Dominic Szablewski. |
| **esp-wifi-connect** | `components/esp-wifi-connect/` | **MIT** | Wi-Fi provisioning helper component. |
| **stb_image** | `external/ibreader/third_party/` (if linked via `ibreader`) | **MIT / Public Domain** | Sean Barrett (`stb`). |
| **zlib** (`espressif__zlib`) | `managed_components/espressif__zlib/` | **zlib License** | Copyright Jean-loup Gailly and Mark Adler. |
| **libpng** (`espressif__libpng`) | `managed_components/espressif__libpng/` | **libpng-2.0 License** | PNG Reference Library authors. |

---

## 6. First-Party Submodules & Commercial Distribution Note

- **`external/inkbook`**, **`external/ibreader`**, **`external/libweread`**, **`external/weread-app`**: First-party repositories developed within this five-repository reader ecosystem (no conflicting third-party copyleft obligations).
- **Platform / Service Terms Notice**: `external/libweread` and `external/weread-app` interact with WeRead (微信读书) endpoints. While the code itself is first-party, any public commercial sale of pre-installed hardware integrating WeRead features requires separate legal/business review of the applicable WeRead Terms of Service.

---

## 7. Removed Proprietary / Restricted Assets (Enforced by CI)

The following assets were audited on 2026-12-30 and permanently removed; `tools/checks/check_dependencies.py` and `tools/firmware/verify_{470,single}.py` enforce non-reintroduction:
- FocalTech proprietary touch binary `ft6336u_v04_app.bin` and boot updater (`main/boards/common/input/touch/ft6336u/`).
- Xiaomi `MiSans` source `.ttf`, `.ef`, `.fontpack`, `MiSans-License.pdf`, and `font_misans_regular_160_2.c`.
- `CC BY-SA 4.0` `wordfreq 3.1.1` pinyin dictionary builder (`tools/ime/`) and dead CloudZao online dictionary downloader.
- Stock vendor trademarks (`Metalio`, `墨塔`, `CloudZao`, `WorkBuddy`, `百问`), stock logo/shutdown artwork, unused stock app icons, `tools/firmware-pocket-skill/`, and `tools/a2i1/A2I1_GUI.exe`.
