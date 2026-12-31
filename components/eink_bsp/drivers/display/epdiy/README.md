# EPDiy Parallel E-Paper Display Driver (`LGPL-3.0` License Isolation)

> **License Notice**: This directory contains the EPDiy parallel e-paper display
> driver derived from [vroland/epdiy](https://github.com/vroland/epdiy),
> licensed under **GNU Lesser General Public License v3.0 (`LGPL-3.0`)**.
>
> Sub-files under `waveforms/` carrying `LICENSE.gray8` (`my_gray8_*.h`) are
> licensed under **Apache-2.0** (Copyright 2026 mindreset).

## Build & Link Isolation Boundary

Per `docs/eink-bsp-contract.md` (v1.0, Redline #4):

1. **Opt-in per board**: Sources in this directory are compiled **ONLY** when
   explicitly listed in the active board's `board.cmake` (currently
   `components/eink_bsp/boards/metalio_eink4_plus/board.cmake`). SPI-panel boards
   such as `metalio_eink4` and `metalio_eink4_lite` compile **zero** objects
   from this directory.
2. **No cross-boundary LTO**: `components/eink_bsp` does not enable
   `INTERPROCEDURAL_OPTIMIZATION`, preserving relinkable static-archive
   boundaries for `LGPL-3.0` compliance or drop-in replacement by an Apache-2.0
   `esp_lcd` driver in Track C.
3. **Zero reverse dependencies**: This directory must never include `main/`,
   `lvgl`, `external/*`, `nvs*`, network/BT headers, or `CONFIG_METALIO_*` /
   `CONFIG_PRODUCT_*` / `CONFIG_BOARD_TYPE_*` / `CONFIG_DISPLAY_BACKEND_*`
   macros. All board pinouts and electrical constants are supplied via
   `boards/<board>/board_pins.h` or explicit runtime configuration structs.
