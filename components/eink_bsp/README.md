# `eink-bsp` — Pure-Hardware E-Ink Board Support Package

`eink-bsp` (`eink_bsp`) is a standalone, pure-hardware Board Support Package for ESP-IDF v6.1 E-Ink devices (`esp32s3`, `esp32s31`). It enforces strict **mechanism-vs-policy separation**:

- **Hardware mechanism only**: board hardware facts & capability bitmaps (`BoardProfile`), shared bus & Flash-quiesce locking, SoC sleep hooks, display drivers (SPI `SSD1677` / optional parallel `EPDiy`), physical keys & touch controllers, power/sleep/fuel-gauge/charger drivers, optional frontlight PWM, and SDMMC/USB-MSC block storage.
- **Zero upper-layer reverse dependencies**: no UI frameworks, no networking/Wi-Fi/HTTP/Bluetooth, no NVS user preferences, no e-book stack, no product-specific Kconfig macros, and no proprietary touch firmware binaries.
- **Pure C11 public contract**: every public header compiles cleanly on a native host without `ESP_PLATFORM` in strict C11 and C++20.

---

## 1. Public C11 Contract Headers (`include/`, Contract v1.0)

| Header | Purpose |
|---|---|
| [`include/bsp_types.h`](include/bsp_types.h) | Contract version (`EINK_BSP_CONTRACT_MAJOR=1`, `EINK_BSP_CONTRACT_MINOR=0`), platform-neutral `bsp_err_t`, and `ESP_PLATFORM`-guarded `bsp_err_from_esp()`. |
| [`include/bsp_profile.h`](include/bsp_profile.h) | `bsp_board_profile_t`, hardware capability flags (`bsp_cap_flags_t`), panel geometry (`bsp_panel_geometry_t`), physical hints (`bsp_hw_hints_t`), `bsp_board_init()`, `bsp_board_get_profile()`, `bsp_bus_quiesce_for_flash()`, and `bsp_has_cap()`. |
| [`include/bsp_display.h`](include/bsp_display.h) | `bsp_display_ops_t` & `bsp_display_caps_t`: unified `I1`/`I4`/`L8` polarity, portrait coordinate convention, `FAST`/`BALANCED`/`CLEAR`/`FULL` refresh modes, async `submit()`/`wait()`, sleep/wake, optional VCOM and temperature hooks. |
| [`include/bsp_input.h`](include/bsp_input.h) | `bsp_input_ops_t`: normalized `BSP_KEY_*` edges (including off-screen cover virtual keys `BSP_KEY_COVER_*`), portrait-aligned touch events, sampling pause refcounting, and wake-key latching. |
| [`include/bsp_power.h`](include/bsp_power.h) | `bsp_power_ops_t`: `boot_prepare()`, wake reason, battery/charger telemetry, power rails, 3-stage light sleep with `cancel_cb`, hardware power-off vs deep sleep, and CPU frequency hooks. |
| [`include/bsp_frontlight.h`](include/bsp_frontlight.h) | Optional extension: `bsp_frontlight_ops_t` for pure-hardware brightness/warmth output and `force_off()` (returns `NULL` on boards without frontlight). |
| [`include/bsp_audio.h`](include/bsp_audio.h) | Optional extension: `bsp_audio_ops_t` for a speaker at a fixed rate, filled from the interrupt (returns `NULL` on boards without one). |
| [`include/bsp_storage.h`](include/bsp_storage.h) | Optional extension: `bsp_storage_ops_t` for SD mount/unmount, light-sleep `park_for_sleep()`/`restore_from_sleep()`, and optional TinyUSB MSC handoff (returns `NULL` on boards without SD). |

Default weak fallbacks live in [`src/bsp_defaults.c`](src/bsp_defaults.c), so boards without optional subsystems (such as frontlight or storage) automatically return `NULL` / `BSP_OK`.

---

## 2. Built-In Boards (`boards/`)

| Board Directory | `board_id` | SoC | Panel (Default Portrait) | Display Driver | Key Hardware Capabilities |
|---|---|---|---|---|---|
| [`boards/metalio_eink4_plus`](boards/metalio_eink4_plus) | `metalio-eink4-plus` | `esp32s31` | `684×1216` 4bpp (16-gray, 297 PPI) | `EPDiy` parallel (opt-in LGPL-3.0) | Touch + cover keys (`FT6336U`), warm/cool frontlight, VCOM calib, page wipe, `PCA9555`, `BQ27220`/`CX2271`, `CX25601N`, `PCF8563`, `SC7A20H`, SDMMC, USB MSC, HW power-off |
| [`boards/metalio_eink4`](boards/metalio_eink4) | `metalio-eink4` | `esp32s3` | `480×800` 1bpp (235 PPI) | `SSD1677` SPI | Touch + cover keys (`CST816S`), `TCA9555`, `BQ27220`, `CX25601N`, `PCF8563`, `SC7A20H`, SDMMC, shared-PHY USB MSC, HW power-off |
| [`boards/metalio_eink4_lite`](boards/metalio_eink4_lite) | `metalio-eink4-lite` | `esp32s3` | `480×800` 1bpp (235 PPI) | `SSD1677` SPI | Touch + cover keys (`CST816S`), ADC battery/charge detect, `PCF8563`, `SC7A20H`, SDMMC, shared-PHY USB MSC, HW power-off |
| [`boards/generic_s3_spi_epd`](boards/generic_s3_spi_epd) | `generic-s3-spi-epd` | `esp32s3` | `480×800` 1bpp (235 PPI) | `SSD1677` SPI | Pure-GPIO validation board: 1-bit SDMMC + 5 GPIO buttons (`BOOT`/`PAGE_PREV`/`PAGE_NEXT`/`BACK`/`CONFIRM`); zero I2C, zero touch, zero frontlight, zero EPDiy |

Only the active board's `BSP_BOARD_SRCS` and `BSP_BOARD_REQUIRES` are compiled (two-pass `CMAKE_BUILD_EARLY_EXPANSION` in [`CMakeLists.txt`](CMakeLists.txt)); unselected drivers compile zero objects.

---

## 3. Adding a New Board (4 Steps, Zero Application Code Changes)

1. **Register the Kconfig symbol**: add `config BSP_BOARD_<UPPER_NAME>` (with `depends on IDF_TARGET_<SOC>`) inside [`Kconfig`](Kconfig).
2. **Create `boards/<board_name>/`**:
   - `board.cmake`: declare `BSP_BOARD_TARGET`, `BSP_BOARD_DISPLAY_DRIVER`, `BSP_BOARD_SRCS`, `BSP_BOARD_REQUIRES`, and optional `BSP_BOARD_LDFRAGMENTS` / `BSP_BOARD_SOC_HOOKS`.
   - `sdkconfig.defaults`: set `CONFIG_IDF_TARGET="..."` and `CONFIG_BSP_BOARD_<UPPER_NAME>=y` plus any hardware memory/PM defaults.
   - `board_profile.c`: return your static `bsp_board_profile_t` (`EINK_BSP_CONTRACT_MAJOR`/`MINOR`, `board_id`, `caps`, `key_mask`, `panel`, `hints`).
   - Board glue files (`board_display.cc`, `board_input.cc`, `board_power.cc`, and optional `board_frontlight.c` / `board_storage.cc`).
3. **Add missing chip drivers (if needed)**: place reusable IC drivers under `drivers/<category>/<ic>/` and reference them only in the `board.cmake` files that physically populate that IC.
4. **Verify on host & build**:
   ```sh
   ./test_host/run_host_tests.sh
   idf.py -DBSP_BOARD=<board_name> -DIDF_TARGET=<soc> build
   ```
   Application layers query `bsp_board_get_profile()`, `bsp_has_cap()`, and `bsp_display_get()->ops->get_caps()` at runtime, so unsupported features (frontlight, touch, VCOM, USB MSC) automatically hide without touching upper-layer code.

---

## 4. Host Contract Test Suite (No ESP-IDF Required)

Run the standalone C11 + C++20 Host contract test suite (compiles with `-std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wframe-larger-than=512` and ASan + UBSan across every built-in `boards/*/board_profile.c`):

```sh
./test_host/run_host_tests.sh
```

It validates:
- Pure C11 and C++20 header syntax & double-include idempotence for all 7 `include/bsp_*.h` headers with `-U ESP_PLATFORM`.
- Production `-O2 -Wframe-larger-than=512` stack-frame budget on `src/bsp_defaults.c`, all `boards/*/board_profile.c`, and `test_host/test_bsp_contract.c`.
- Contract version, geometry, CPU/battery/charge-current invariants, `bsp_has_cap()` consistency, board-specific capability matrices, and weak-default behavior in `src/bsp_defaults.c`.

---

## 5. Consuming `eink-bsp` After `git subtree split`

Once split into its own Git repository (via `tools/firmware/split_eink_bsp.sh --branch eink-bsp-split` in `eink-firmware`), upper-layer firmware projects can consume it with zero source changes in either of two ways:

### Option A: ESP-IDF Component Manager (`idf_component.yml`)

```yaml
dependencies:
  eink_bsp:
    git: https://github.com/<org>/eink-bsp.git
    version: "^1.0.0"
```

### Option B: Git Submodule + `EXTRA_COMPONENT_DIRS`

```sh
git submodule add https://github.com/<org>/eink-bsp.git components/eink_bsp
```

Or add the submodule directory to `EXTRA_COMPONENT_DIRS` in the project's top-level `CMakeLists.txt`, then select the board via `-DBSP_BOARD=<board_name>` (or `menuconfig` → *E-Ink BSP Hardware Configuration*).

> **Board-specific ESP Component Registry note**: `metalio_eink4_plus` (`esp32s31`) and `generic_s3_spi_epd` (`esp32s3`) use only built-in ESP-IDF components. When consuming `metalio_eink4` or `metalio_eink4_lite` (`esp32s3`), also include `espressif/esp_lcd_touch_cst816s` (and `espressif/esp_io_expander_tca95xx_16bit` for `metalio_eink4`) in your project's `idf_component.yml`.

---

## 6. License Breakdown

- **Core `eink-bsp` (contracts, profiles, board glue, tests, build system)**: **MIT License** — see [`LICENSE`](LICENSE).
- **Optional `drivers/display/epdiy/`**: **LGPL-3.0** (derived from `vroland/epdiy`), compiled **only** when opted in by a parallel-panel board's `board.cmake`. Enforces **Scheme B** non-LTO isolation (`INTERPROCEDURAL_OPTIMIZATION FALSE` + `-fno-lto` in [`CMakeLists.txt`](CMakeLists.txt)) so `libeink_bsp.a` stays relinkable. See [`drivers/display/epdiy/README.md`](drivers/display/epdiy/README.md).
- **Custom Gray8 waveforms (`drivers/display/epdiy/waveforms/my_gray8_*.h`)**: **Apache-2.0** (Copyright 2026 mindreset; see `drivers/display/epdiy/waveforms/LICENSE.gray8`).
- **SPI EPD driver (`drivers/display/ssd1677/`)**: **Apache-2.0 / MIT**.
