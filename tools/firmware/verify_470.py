#!/usr/bin/env python3
"""Check both domestic 470 builds, their flash layout and linked features. No device needed."""

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SLOT_SIZE = 5 * 1024 * 1024

# Check linked code, not SDK archives, which IDF can build for both profiles.
STOCK_ONLY = (
    "ble_hs_init", "nimble_port_init", "BlePageTurnerInit", "BluetoothAudio_", "BTAudioCodec",
    "UartEthModem::", "Nt26Board::", "PhoneCall", "SmsModem", "ConversationController::",
    "AssistantScreen::", "WorkBuddyScreen::", "McpServer::", "ChatActivation::",
    "AudioRuntime::", "AudioService::", "AppAudio", "AppRecord", "Audiobook",
    "opus_encode", "opus_decode", "mp3dec_", "_binary_factory_test_audio_ogg",
)
READER_ONLY = (
    "WeReadScreen::Create()", "wr_hal_esp32_create", "wr_auth_start_qr", "wr_auth_poll_qr",
    "wr_auth_login", "wr_auth_refresh", "wr_shelf_sync_ids", "wr_shelf_fetch_books",
    "wr_book_get_chapters", "wr_book_cover", "wr_image_read",
    "ibr_shell_create", "weread_provider_get", "rd_source_weread_create",
)
SHARED = (
    "esp_wifi_init", "esp_ota_begin", "EpubDocument::", "SdAccessTransaction::",
    "Frontlight::ApplyOutput", "PanelCalibrationStorageOnUartData",
)


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def image_info(image):
    info = subprocess.check_output([sys.executable, "-m", "esptool", "--chip", "esp32s31",
                                    "image-info", str(image)], text=True)
    require("ESP32-S31" in info, f"{image} wrong target")
    for field in ("Checksum", "Validation hash"):
        require(re.search(rf"^{field}: .* \(valid\)", info, re.MULTILINE), f"{image} invalid {field}")
    return info


def verify(profile, pt):
    build = ROOT / "build" / profile
    reader = profile == "470-reader"
    require((build / "board-profile.txt").read_text().strip() == profile, f"{profile} directory mismatch")
    config = (build / "sdkconfig").read_text().splitlines()
    for key, expected in (("PRODUCT_DOMESTIC", True), ("BOARD_TYPE_METALIO_E_INK4_PLUS", True),
                          ("METALIO_READER", reader), ("BT_ENABLED", not reader), ("BT_NIMBLE_ENABLED", not reader)):
        require((f"CONFIG_{key}=y" in config) == expected, f"{profile} unexpected CONFIG_{key}")

    args = json.loads((build / "flasher_args.json").read_text())
    require(args["extra_esptool_args"]["chip"] == "esp32s31" and args["flash_settings"]["flash_size"] == "16MB",
            f"{profile} wrong chip or flash size")
    pt.offset_part_table = int(args["partition-table"]["offset"], 0)
    raw = (build / args["partition-table"]["file"]).read_bytes()
    table = pt.PartitionTable.from_binary(raw)
    table.verify()
    table.verify_size_fits(16 * 1024 * 1024)
    parts = {p.name: (p.offset, p.size) for p in table}
    require(parts["ota_0"] == (0x80000, SLOT_SIZE) and parts["ota_1"] == (0x580000, SLOT_SIZE),
            f"{profile} unexpected OTA slots")
    parts["partition-table"] = (pt.offset_part_table, pt.PARTITION_TABLE_SIZE)
    parts["bootloader"] = (0x2000, pt.offset_part_table - 0x2000)
    files = args["flash_files"]
    require(len(files) == 6, f"{profile} unexpected flash file count")
    for role in ("bootloader", "partition-table", "otadata", "app", "resources", "font_data"):
        offset, limit = parts["ota_0" if role == "app" else role]
        image = build / args[role]["file"]
        require(files.get(hex(offset)) == args[role]["file"] and 0 < image.stat().st_size <= limit,
                f"{profile} invalid offset or size for {role}")

    app = build / args["app"]["file"]
    elf = app.with_suffix(".elf")
    image_info(build / args["bootloader"]["file"])
    info = image_info(app)
    require(hashlib.sha256(elf.read_bytes()).hexdigest() in info, f"{profile} ELF and binary mismatch")
    symbols = subprocess.check_output(["riscv32-esp-elf-nm", "-C", "--defined-only", str(elf)], text=True)
    if reader:
        touch = ROOT / "main/boards/common/input/touch/ft6336u/firmware/ft6336u_v04_app.bin"
        require("_binary_ft6336u_" not in symbols and "Ft6336uUpgradeRun" not in symbols,
                "470-reader still links the touch controller updater")
        require(touch.read_bytes() not in app.read_bytes(), "470-reader still embeds the touch firmware")
    for name in READER_ONLY:
        require((name in symbols) == reader, f"{profile} unexpected symbol state for {name}")
    for name in SHARED + STOCK_ONLY:
        require((name in symbols) == (not reader or name in SHARED), f"{profile} unexpected symbol state for {name}")

    size = app.stat().st_size
    print(f"{profile:12} {size:,} bytes, {SLOT_SIZE - size:,} bytes free per slot")
    return size, raw, files


def main():
    require("IDF_PATH" in os.environ, "Activate ESP-IDF 6.1 first")
    sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
    import gen_esp32part as pt

    stock, table, files = verify("470", pt)
    reader, reader_table, reader_files = verify("470-reader", pt)
    require(table == reader_table and files == reader_files, "Flash layouts differ")
    require(reader < stock, "Reader image did not shrink")
    print(f"PASS  Identical partition tables and flash offsets, {stock - reader:,} bytes saved ({1-reader/stock:.1%})")


if __name__ == "__main__":
    main()
