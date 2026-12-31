#!/usr/bin/env python3
"""Verify 470-reader-single single-slot build, 10 MiB user_font layout and linked features."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from verify_470 import READER_ONLY, ROOT, STOCK_ONLY, image_info, require

PROFILE = "470-reader-single"
FLASH_SIZE = 16 << 20
APP_SLOT_SIZE = 4480 * 1024
USER_FONT_SIZE = 10 * 1024 * 1024
EXPECTED = [
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("otadata", 1, 0, 0xF000, 0x2000),
    ("phy_init", 1, 1, 0x11000, 0x1000),
    ("ota_0", 0, 0x10, 0x20000, APP_SLOT_SIZE),
    ("resources", 1, 0x82, 0x480000, 0x60000),
    ("coredump", 1, 3, 0x4E0000, 0x10000),
    ("font_data", 1, 0x40, 0x4F0000, 0x110000),
    ("user_font", 1, 0x41, 0x600000, USER_FONT_SIZE),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build" / PROFILE)
    cli_args = parser.parse_args()
    require("IDF_PATH" in os.environ, "Activate ESP-IDF 6.1 first")
    sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
    import gen_esp32part as pt

    build = cli_args.build_dir.resolve()
    require((build / "board-profile.txt").read_text().strip() == PROFILE, "Wrong board profile")
    config = set((build / "sdkconfig").read_text().splitlines())
    for key, expected in (
        ("PRODUCT_DOMESTIC", True),
        ("BOARD_TYPE_METALIO_E_INK4_PLUS", True),
        ("METALIO_READER", True),
        ("WR_WITH_IKB", True),
        ("METALIO_SINGLE_SLOT", True),
        ("METALIO_LINKUI", False),
        ("BT_ENABLED", False),
        ("BT_NIMBLE_ENABLED", False),
        ("ESP_WIFI_NVS_ENABLED", True),
        ("LV_USE_FS_FROGFS", False),
        ("LV_USE_DRAW_VG_LITE", False),
    ):
        require((f"CONFIG_{key}=y" in config) == expected, f"Unexpected CONFIG_{key}")

    args = json.loads((build / "flasher_args.json").read_text())
    require(
        args["extra_esptool_args"]["chip"] == "esp32s31"
        and args["flash_settings"]["flash_size"] == "16MB",
        "Incompatible target or flash size",
    )
    pt.offset_part_table = int(args["partition-table"]["offset"], 0)
    raw = (build / args["partition-table"]["file"]).read_bytes()
    table = pt.PartitionTable.from_binary(raw)
    table.verify()
    table.verify_size_fits(FLASH_SIZE)
    actual = [(p.name, p.type, p.subtype, p.offset, p.size) for p in table]
    require(actual == EXPECTED, f"Partition table mismatch: {actual}")
    for name, _, _, offset, size in EXPECTED:
        if name in ("ota_0", "resources", "coredump", "font_data", "user_font"):
            require(offset % 0x10000 == 0 and size % 0x10000 == 0, f"{name} is not 64 KiB MMU aligned")

    parts = {p.name: (p.offset, p.size) for p in table}
    parts["partition-table"] = (pt.offset_part_table, pt.PARTITION_TABLE_SIZE)
    parts["bootloader"] = (0x2000, pt.offset_part_table - 0x2000)
    files = args["flash_files"]
    require(len(files) == 6, f"Unexpected flash file count: {len(files)}")
    for role in ("bootloader", "partition-table", "otadata", "app", "resources", "font_data"):
        offset, limit = parts["ota_0" if role == "app" else role]
        image = build / args[role]["file"]
        require(
            files.get(hex(offset)) == args[role]["file"] and 0 < image.stat().st_size <= limit,
            f"Invalid offset or size for {role}",
        )

    app = build / args["app"]["file"]
    elf = app.with_suffix(".elf")
    image_info(build / args["bootloader"]["file"])
    info = image_info(app)
    require(hashlib.sha256(elf.read_bytes()).hexdigest() in info, "ELF and binary mismatch")

    symbols = subprocess.check_output(["riscv32-esp-elf-nm", "-C", "--defined-only", str(elf)], text=True)
    touch = ROOT / "main/boards/common/input/touch/ft6336u/firmware/ft6336u_v04_app.bin"
    require(not touch.exists(), "Proprietary touch binary ft6336u_v04_app.bin must not exist in repo")
    require("_binary_ft6336u_" not in symbols and "Ft6336uUpgradeRun" not in symbols,
            "Touch updater still linked")

    for name in READER_ONLY + (
        "RomFontInstallFromFile",
        "RomFontAcquire",
        "esp_wifi_init",
        "EpubDocument::",
        "Frontlight::ApplyOutput",
    ):
        require(name in symbols, f"Missing expected symbol {name}")
    require(b"user_font" in app.read_bytes() and b"MRFONT1" in app.read_bytes(),
            "Missing ROM user_font partition metadata in binary")
    for name in STOCK_ONLY:
        require(name not in symbols, f"Unexpected stock symbol {name}")

    app_size = app.stat().st_size
    fp_size = (build / args["font_data"]["file"]).stat().st_size
    print(f"{PROFILE:20} app={app_size:,} B ({APP_SLOT_SIZE - app_size:,} B free in 4.375 MiB slot)")
    print(f"{'font_data':20} {fp_size:,} B / {parts['font_data'][1]:,} B ({parts['font_data'][1] - fp_size:,} B free)")
    print(f"{'user_font':20} {USER_FONT_SIZE:,} B (10.00 MiB dedicated ROM font partition @ 0x600000)")
    print(f"PASS  {PROFILE} verified (SHA256 {hashlib.sha256(app.read_bytes()).hexdigest()})")


if __name__ == "__main__":
    main()
