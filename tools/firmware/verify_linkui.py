#!/usr/bin/env python3
"""Offline LinkUI checks. No serial, no device access, no output images."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import zlib

from linkui_assets import ENTRY, HEADER
from verify_470 import ROOT, SLOT_SIZE, READER_ONLY, STOCK_ONLY, image_info, require

START = 0x20000
END = START + SLOT_SIZE
SECTOR = 4096
FLASH_SIZE = 16 << 20
PROFILE = "470-reader-linkui"
EXPECTED = [
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("otadata", 1, 0, 0xf000, 0x2000),
    ("ota_0", 0, 0x10, START, SLOT_SIZE),
    ("assets", 1, 0x82, END, 0x700000),
    ("storage", 1, 0x82, 0xc20000, 0x3e0000),
]


def check_table(raw):
    sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
    import gen_esp32part as pt
    pt.offset_part_table = 0x8000
    table = pt.PartitionTable.from_binary(raw)
    table.verify()
    table.verify_size_fits(FLASH_SIZE)
    require([(p.name, p.type, p.subtype, p.offset, p.size) for p in table] == EXPECTED,
            "Not the supported LinkUI layout")
    require(not any(p.encrypted or p.readonly for p in table), "Unexpected partition flags")


def check_assets(build, app):
    generated = build / "esp-idf/main/generated"
    font = (generated / "linkui_font.bin").read_bytes()
    icons = (generated / "linkui_icons.bin").read_bytes()
    require(font and icons and font in app and icons in app, "Missing embedded assets")
    magic, version, flags, count, index, base, _ = HEADER.unpack_from(font)
    require((magic, version, flags, index) == (b"EFNT", 1, 0, HEADER.size) and
            base == index + count * ENTRY.size, "Invalid UI font header")
    glyphs = set()
    last = -1
    for key, offset, length, _ in ENTRY.iter_unpack(font[index:base]):
        require(key > last and base <= offset < offset + length <= len(font), "Invalid glyph entry")
        size = (key >> 16) & 65535
        require(size in (25, 30) and key & 65535 == 2, "Unexpected font variant")
        glyphs.add((size, chr(key >> 32)))
        last = key
    for size in (25, 30):
        for c in "微信读书登录扫码书架目录设置网络0123456789":
            require((size, c) in glyphs, f"Missing {size}px glyph {c}")
    names = set()
    for line in (generated / "linkui_icons.inc").read_text().splitlines():
        match = re.fullmatch(r'\s*\{"([\w.-]+)", (\d+), (\d+)\},', line)
        require(match, "Invalid icon entry")
        name, offset, length = match.groups()
        offset, length = int(offset), int(length)
        require(name not in names and offset < offset + length <= len(icons), "Invalid icon bounds")
        names.add(name)
        if name.endswith(".spng"):
            require(icons[offset:offset + 7] == b"_SPNG__", f"Bad SPNG header {name}")
    expected = {p.stem + (".spng" if p.suffix == ".png" else p.suffix)
                for p in (ROOT / "main/assets/device").iterdir() if p.suffix in (".png", ".a2i1")}
    require(names == expected, "Incomplete icon set")
    print(f"Embedded {count} glyphs ({len(font):,} bytes), {len(names)} icons ({len(icons):,} bytes)")


def check_build(build):
    require((build / "board-profile.txt").read_text().strip() == PROFILE, "Wrong profile")
    config = set((build / "sdkconfig").read_text().splitlines())
    for key in ("BOARD_TYPE_METALIO_E_INK4_PLUS", "PRODUCT_DOMESTIC", "METALIO_READER", "METALIO_LINKUI",
                "NVS_BDL_STACK", "ESP_COREDUMP_ENABLE_TO_NONE"):
        require(f"CONFIG_{key}=y" in config, f"Expected CONFIG_{key}")
    for key in ("BT_ENABLED", "ESP_WIFI_NVS_ENABLED", "WIFI_RMT_NVS_ENABLED", "ESP_COREDUMP_ENABLE",
                "ESP_PHY_CALIBRATION_AND_DATA_STORAGE", "SECURE_BOOT", "SECURE_FLASH_ENC_ENABLED"):
        require(f"CONFIG_{key}=y" not in config, f"Unexpected CONFIG_{key}")
    args = json.loads((build / "flasher_args.json").read_text())
    require(args["extra_esptool_args"]["chip"] == "esp32s31" and
            args["flash_settings"]["flash_size"] == "16MB", "Incompatible target")
    require(args["flash_files"] == {} and args["write_flash_args"] == ["--linkui-offline-only"] and
            (build / "flash_args").read_text().strip() == "--linkui-offline-only", "Full flash still enabled")
    require(int(args["partition-table"]["offset"], 0) == 0x8000 and
            int(args["app"]["offset"], 0) == START, "Wrong offsets")
    table = (build / args["partition-table"]["file"]).read_bytes()
    check_table(table)
    path = build / args["app"]["file"]
    app = path.read_bytes()
    require(0 < len(app) <= SLOT_SIZE, "Application does not fit")
    elf = path.with_suffix(".elf")
    require(hashlib.sha256(elf.read_bytes()).hexdigest() in image_info(path), "Image and ELF mismatch")
    symbols = subprocess.check_output(["riscv32-esp-elf-nm", "-C", "--defined-only", str(elf)], text=True)
    for name in READER_ONLY + ("esp_wifi_init", "EpubDocument::", "Frontlight::ApplyOutput",
                              "__wrap_nvs_flash_init_partition_bdl", "__wrap_sdmmc_write_sectors",
                              "__wrap_sdmmc_erase_sectors", "__wrap_esp_flash_write",
                              "__wrap_esp_flash_erase_region", "__wrap_esp_flash_erase_chip",
                              "__wrap_esp_flash_write_encrypted"):
        require(name in symbols, f"Missing {name}")
    for name in STOCK_ONLY + ("WifiConfigStorage_Init", "Ft6336uUpgradeRun", "_binary_ft6336u_", "PanelCalibrationStorageOnUartData",
                              "esp_ota_begin", "esp_ota_write", "esp_ota_set_boot_partition",
                              "esp_core_dump_image_erase", "esp_core_dump_image_get"):
        require(name not in symbols, f"Unexpected {name}")
    require(not re.search(r" [Tt] (?:esp_flash_(?:write|erase)|esp_partition_(?:write|erase)|"
                          r"nvs_flash_(?:init$|erase))", symbols, re.M), "Flash writer still linked")
    touch = ROOT / "main/boards/common/input/touch/ft6336u/firmware/ft6336u_v04_app.bin"
    require(not touch.exists(), "Proprietary touch binary ft6336u_v04_app.bin must not exist in repo")
    require(b"/metalio/linkui-reader" in app and b"/.linkui-test" in app, "Missing SD isolation")
    check_assets(build, app)
    print(f"{PROFILE} {len(app):,} bytes, {SLOT_SIZE - len(app):,} bytes free, SHA256 {hashlib.sha256(app).hexdigest()}")
    return table, app


def simulate(original, app):
    require(len(original) == FLASH_SIZE and 0 < len(app) <= SLOT_SIZE, "Invalid simulation inputs")
    end = START + (len(app) + SECTOR - 1) // SECTOR * SECTOR
    require(START % SECTOR == 0 and end <= END, "Sector erase would exceed slot")
    flash = bytearray(original)
    flash[START:end] = b"\xff" * (end - START)
    flash[START:START + len(app)] = app
    require(flash[:START] == original[:START] and flash[end:] == original[end:] and
            flash[START:START + len(app)] == app, "Simulated write outside plan")
    # Restoring the trimmed app alone could miss bytes at the end of the slot.
    flash[START:END] = original[START:END]
    require(flash == original, "Simulated full-slot restore failed")
    return end


def check_backup(directory, table, app):
    sums = {name: digest for digest, name in
            (line.split(maxsplit=1) for line in (directory / "SHA256SUMS").read_text().splitlines())}

    def read(name):
        data = (directory / name).read_bytes()
        require(hashlib.sha256(data).hexdigest() == sums[name], f"Invalid backup {name}")
        return data

    flash = read("original-flash-16MiB.bin")
    sector = read("original-partition-sector.bin")
    boot = read("original-bootloader.bin")
    stock = read("original-application.bin")
    require(len(flash) == FLASH_SIZE and flash[0x8000:0x9000] == sector == table.ljust(SECTOR, b"\xff"),
            "Factory partition sector mismatch")
    require(flash[0x2000:0x2000 + len(boot)] == boot and len(boot) <= 0x6000, "Original bootloader mismatch")
    require(flash[START:START + len(stock)] == stock and len(stock) <= SLOT_SIZE, "Original app mismatch")
    image_info(directory / "original-bootloader.bin")
    image_info(directory / "original-application.bin")
    require(stock[80:112].rstrip(b"\0") == b"linkui" and stock[48:80].rstrip(b"\0") == b"3dd88c0b",
            "Unreviewed LinkUI version")
    # Flash mode/size/frequency, target revisions, secure version and MMU page size.
    for start, stop in ((2, 4), (12, 19), (36, 40), (208, 213)):
        require(stock[start:stop] == app[start:stop], f"Incompatible header at {start:#x}")
    seq, state, crc = struct.unpack_from("<I20xII", flash, 0xf000)
    require(seq == 1 and state == 2 and crc == zlib.crc32(flash[0xf000:0xf004], 0xffffffff)
            and flash[0x10000:0x11000] == b"\xff" * SECTOR, "Unexpected factory OTA selection")
    end = simulate(flash, app)
    print(f"Simulation only: erase [{START:#x}, {end:#x}), preserve all other bytes.")
    print(f"Restored [{START:#x}, {END:#x}) in memory. All {len(flash):,} original bytes match.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build" / PROFILE)
    parser.add_argument("--backup", type=Path, help="Local, read-only factory backup directory")
    args = parser.parse_args()
    require("IDF_PATH" in os.environ, "Activate ESP-IDF 6.1 first")
    table, app = check_build(args.build_dir)
    if args.backup:
        check_backup(args.backup, table, app)
    else:
        print("No backup supplied. Factory compatibility and restoration remain unverified.")


if __name__ == "__main__":
    main()
