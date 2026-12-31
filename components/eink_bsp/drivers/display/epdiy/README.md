# EPDiy Parallel E-Paper Display Driver (`LGPL-3.0` Scheme B Isolation)

> **License Notice**: This directory contains the EPDiy parallel e-paper display
> driver derived from [vroland/epdiy](https://github.com/vroland/epdiy),
> licensed under **GNU Lesser General Public License v3.0 (`LGPL-3.0`)**.
> Full license texts are provided at the repository root in
> [`LICENSES/LGPL-3.0.txt`](../../../../../LICENSES/LGPL-3.0.txt) and
> [`LICENSES/GPL-3.0.txt`](../../../../../LICENSES/GPL-3.0.txt).
>
> Sub-files under `waveforms/` carrying `LICENSE.gray8` (`my_gray8_*.h`) are
> licensed under **Apache-2.0** (Copyright 2026 mindreset).

## Notice of Modifications (LGPL-3.0 §4)

Relative to upstream `vroland/epdiy`, this directory carries prominent
modifications retained as open source under `LGPL-3.0`:

- ESP32-S31 RISC-V parallel LCD driver and vector-extension stub (`epdiy_riscv_ve_stub.c`, `output_lcd/lcd_driver.c`, `output_lcd/render_lcd.c`).
- Safe scan cancellation, feeder drain, and lifecycle fault-injection hardening in `output_lcd/render_lcd.c`.
- Board adapter integration (`panel/epd_board_adapter.c`, `epd_panel.c`) and dual PMIC support (`tps65185/`, `sy7636a/`).
- Built-in waveform table trimming and custom gray8 waveforms (`waveforms/my_waveform*.c`).

## Build & Relinking Boundary (Scheme B, LGPL-3.0 §4d)

Per `docs/eink-bsp-contract.md` (v1.0, Redline #4) and Track C Wave 6.2:

1. **Opt-in per board**: Sources in this directory are compiled **ONLY** when
   explicitly listed in the active board's `board.cmake` (currently
   `components/eink_bsp/boards/metalio_eink4_plus/board.cmake`). SPI-panel boards
   (`metalio_eink4`, `metalio_eink4_lite`, `generic_s3_spi_epd`) compile **zero**
   objects from this directory.
2. **Strict non-LTO static archive boundary**: `components/eink_bsp/CMakeLists.txt`
   explicitly sets `INTERPROCEDURAL_OPTIMIZATION FALSE` on `eink_bsp` **and**
   passes `-fno-lto` on every `drivers/display/epdiy/*.c` translation unit. Even
   though the application target links with LTO enabled, every EPDiy object in
   `libeink_bsp.a` is emitted as plain relocatable RISC-V ELF machine code with
   no `.gnu.lto_*` / `__gnu_lto_slim` sections.
3. **Zero reverse dependencies**: This directory must never include `main/`,
   `lvgl`, `external/*`, `nvs*`, network/BT headers, or `CONFIG_METALIO_*` /
   `CONFIG_PRODUCT_*` / `CONFIG_BOARD_TYPE_*` / `CONFIG_DISPLAY_BACKEND_*`
   macros.

### Relinking Instructions (LGPL-3.0 §4d(0))

To replace or modify EPDiy and relink a firmware image:

1. Activate ESP-IDF v6.1 (`source $IDF_PATH/export.sh`).
2. Modify any source file under `components/eink_bsp/drivers/display/epdiy/`.
3. Rebuild the firmware archive and executable with:
   ```sh
   python3 tools/firmware/build_board.py 470-reader --build-dir /tmp/relink-470
   ```
   (or swap the rebuilt `esp-idf/eink_bsp/libeink_bsp.a` into the linker command
   line alongside the remaining component `.a` archives and object files to
   re-produce `EInk-Reader-470.elf` and `EInk-Reader-470.bin`).
4. Flash the relinked image onto an unlocked device (do not lock production
   hardware with non-user-relinkable Secure Boot if distributing under Scheme B).
