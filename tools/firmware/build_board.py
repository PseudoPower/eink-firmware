#!/usr/bin/env python3
"""Build an E-Ink firmware in an isolated build/configuration directory.

The reader is the project in the root. Profiles that end in -cartos build runtimes/cartos instead."""

import argparse
import os
import re
from pathlib import Path
import subprocess
import sys

from resolve_version import render_header, resolve as resolve_fw_version, write_header_if_changed

ROOT = Path(__file__).resolve().parents[2]
BSP_BOARDS_DIR = ROOT / "components/eink_bsp/boards"
ALIASES = {
    "470": "metalio_eink4_plus",
    "470-reader": "metalio_eink4_plus",
    "470-reader-single": "metalio_eink4_plus",
    "470-reader-linkui": "metalio_eink4_plus",
    "470-cartos": "metalio_eink4_plus",
    "397": "metalio_eink4",
    "397-reader": "metalio_eink4",
    "397-cartos": "metalio_eink4",
    "397-lite": "metalio_eink4_lite",
    "metalio-e-ink4-plus": "metalio_eink4_plus",
    "metalio-e-ink-4": "metalio_eink4",
    "metalio-e-ink4-lite": "metalio_eink4_lite",
}
LEGACY_BOARD_TYPE = {
    "metalio_eink4_plus": "CONFIG_BOARD_TYPE_METALIO_E_INK4_PLUS",
    "metalio_eink4": "CONFIG_BOARD_TYPE_METALIO_E_INK_4",
    "metalio_eink4_lite": "CONFIG_BOARD_TYPE_METALIO_E_INK4_LITE",
}


def discover_bsp_boards():
    """Auto-discover boards under components/eink_bsp/boards/<board>/."""
    boards = {}
    if not BSP_BOARDS_DIR.is_dir():
        return boards
    for entry in sorted(BSP_BOARDS_DIR.iterdir()):
        if not entry.is_dir():
            continue
        if (entry / "board.cmake").is_file() and (entry / "sdkconfig.defaults").is_file():
            boards[entry.name] = entry
    return boards


def board_target(defaults):
    match = re.search(r'^CONFIG_IDF_TARGET="([a-z0-9]+)"$',
                      defaults.read_text(encoding="utf-8"), re.MULTILINE)
    if not match:
        raise ValueError("Board defaults must declare CONFIG_IDF_TARGET")
    return match.group(1)


def main():
    discovered = discover_bsp_boards()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "board",
        help="470-reader-single, 470-reader-linkui, 470-reader, 470, 470-cartos, 397-reader, 397, 397-cartos, 397-lite, "
             "or a BSP board directory name under components/eink_bsp/boards/; append -global for Global",
    )
    parser.add_argument("action", choices=["build", "reconfigure", "menuconfig"], nargs="?", default="build")
    parser.add_argument("--build-dir", type=Path)
    args = parser.parse_args()
    idf = os.environ.get("IDF_PATH")
    if not idf or not (Path(idf) / "tools/idf.py").is_file():
        parser.error("Activate ESP-IDF 6.1 before running this command")
    international = args.board.endswith("-global")
    linkui = args.board == "470-reader-linkui"
    single = args.board in ("470-reader-single", "470-cartos")
    cartos = args.board.endswith("-cartos") and args.board in ALIASES
    project = ROOT / "runtimes/cartos" if cartos else ROOT
    base_name = args.board[:-7] if international else args.board
    bsp_board = ALIASES.get(base_name, base_name)
    if not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", bsp_board):
        parser.error("Invalid board directory name")
    board_dir = discovered.get(bsp_board)
    if board_dir is None:
        available = ", ".join(sorted(discovered))
        parser.error(f"Unknown board '{bsp_board}' (discovered under components/eink_bsp/boards/: {available})")
    legacy_selection = LEGACY_BOARD_TYPE.get(bsp_board)
    if legacy_selection is None:
        international = False
    try:
        target = board_target(board_dir / "sdkconfig.defaults")
    except (OSError, ValueError) as error:
        parser.error(str(error))
    build = (args.build_dir or ROOT / "build" / args.board).resolve()
    defaults = [ROOT / "sdkconfig.defaults", board_dir / "sdkconfig.defaults"]
    build.mkdir(parents=True, exist_ok=True)
    marker = build / "board-profile.txt"
    if marker.exists() and marker.read_text(encoding="utf-8").strip() != args.board:
        parser.error("Build directory belongs to another board; choose a separate directory")
    config = build / "sdkconfig"

    bsp_selection = "CONFIG_BSP_BOARD_" + bsp_board.upper()
    bsp_choices = re.findall(
        r"^\s*config (BSP_BOARD_\w+)",
        (ROOT / "components/eink_bsp/Kconfig").read_text(encoding="utf-8"),
        re.MULTILINE,
    )
    if bsp_selection.removeprefix("CONFIG_") not in bsp_choices:
        parser.error(f"BSP board symbol {bsp_selection} is not registered in components/eink_bsp/Kconfig")

    legacy_choices = re.findall(
        r"^\s*config (BOARD_TYPE_\w+)",
        (ROOT / "main/Kconfig.projbuild").read_text(encoding="utf-8"),
        re.MULTILINE,
    )
    legacy_choices = [choice for choice in legacy_choices if not choice.endswith("_GLOBAL")]
    if legacy_selection is not None and legacy_selection.removeprefix("CONFIG_") not in legacy_choices:
        parser.error("Board/product selection is not registered in Kconfig.projbuild")

    if config.exists():
        existing_lines = set(config.read_text(encoding="utf-8").splitlines())
        if bsp_selection + "=y" not in existing_lines:
            parser.error("Existing sdkconfig selects a different BSP board")
        if legacy_selection is not None and not any(
            key + "=y" in existing_lines for key in (legacy_selection, legacy_selection + "_GLOBAL")
        ):
            parser.error("Existing sdkconfig selects a different board or product variant")

    if not marker.exists():
        marker.write_text(args.board + "\n", encoding="utf-8")

    selected_defaults = build / "board-selection.defaults"
    selected_text = "".join(
        "CONFIG_" + choice + "=y\n" if "CONFIG_" + choice == bsp_selection else "# CONFIG_" + choice + " is not set\n"
        for choice in bsp_choices
    )
    if legacy_selection is not None:
        selected_text += "".join(
            "CONFIG_" + choice + "=y\n" if "CONFIG_" + choice == legacy_selection
            else "# CONFIG_" + choice + " is not set\n"
            for choice in legacy_choices
        )
    selected_text += ("CONFIG_PRODUCT_GLOBAL=y\n# CONFIG_PRODUCT_DOMESTIC is not set\n" if international
                      else "CONFIG_PRODUCT_DOMESTIC=y\n# CONFIG_PRODUCT_GLOBAL is not set\n")
    # All profiles build unified pure Wi-Fi E-Ink reader firmware.
    selected_text += "CONFIG_METALIO_READER=y\nCONFIG_WR_WITH_IKB=y\n# CONFIG_BT_ENABLED is not set\n"
    if linkui:
        selected_text += (
            "CONFIG_METALIO_LINKUI=y\n"
            "# CONFIG_METALIO_SINGLE_SLOT is not set\n"
            'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/470-linkui.csv"\n'
            "CONFIG_NVS_BDL_STACK=y\n"
            "# CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE is not set\n"
            "# CONFIG_ESP_WIFI_NVS_ENABLED is not set\n"
            "# CONFIG_WIFI_RMT_NVS_ENABLED is not set\n"
            "# CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH is not set\n"
            "CONFIG_ESP_COREDUMP_ENABLE_TO_NONE=y\n"
        )
    elif single:
        selected_text += (
            "# CONFIG_METALIO_LINKUI is not set\n"
            "CONFIG_METALIO_SINGLE_SLOT=y\n"
            f'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="{"../../" if cartos else ""}partitions/470-single.csv"\n'
        )
    else:
        selected_text += "# CONFIG_METALIO_LINKUI is not set\n# CONFIG_METALIO_SINGLE_SLOT is not set\n"
    if cartos and not single:
        # Relative to the project.
        selected_text += 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="../../partitions/16m.csv"\n'
    if not selected_defaults.exists() or selected_defaults.read_text(encoding="utf-8") != selected_text:
        selected_defaults.write_text(selected_text, encoding="utf-8")
    defaults.append(selected_defaults)
    ver_info = resolve_fw_version(ROOT)
    fw_build_version = str(ver_info["project_ver"])
    write_header_if_changed(build / "esp-idf/main/generated/build_version.h", render_header(ver_info))
    command = [
        sys.executable, str(Path(idf) / "tools/idf.py"), "-B", str(build),
        "-D", "IDF_TARGET=" + target,
        "-D", "BSP_BOARD=" + bsp_board,
        "-D", "FW_BUILD_VERSION=" + fw_build_version,
        "-D", "SDKCONFIG=" + str(build / "sdkconfig"),
        "-D", "SDKCONFIG_DEFAULTS=" + ";".join(str(p) for p in defaults),
        args.action,
    ]
    if linkui and args.action == "build":
        # IDF's standard success footer recommends overwriting the bootloader,
        # partition table and OTA data. Do not offer it for single-slot devices.
        with subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE, text=True) as proc:
            for line in proc.stdout:
                if "build complete. To flash, run:" in line:
                    break
                print(line, end="", flush=True)
            proc.communicate()
            result = proc.returncode
        if not result:
            print("LinkUI offline build complete. Run tools/firmware/verify_linkui.py before any device work.")
    else:
        result = subprocess.call(command, cwd=project)
    if result == 0 and args.action == "build":
        # menuconfig and previously cached sdkconfig can override defaults.
        active = set(config.read_text().splitlines())
        expected_product = "CONFIG_PRODUCT_GLOBAL=y" if international else "CONFIG_PRODUCT_DOMESTIC=y"
        if ((bsp_selection + "=y") not in active or
                ("CONFIG_METALIO_LINKUI=y" in active) != linkui or
                ("CONFIG_METALIO_SINGLE_SLOT=y" in active) != single or
                "CONFIG_METALIO_READER=y" not in active or
                (not cartos and "CONFIG_WR_WITH_IKB=y" not in active) or
                "CONFIG_BT_ENABLED=y" in active or
                expected_product not in active):
            parser.error("Unexpected firmware configuration. Check sdkconfig or use a fresh --build-dir.")
        if legacy_selection is None and any(
                line.startswith("CONFIG_BOARD_TYPE_") and line.endswith("=y") for line in active):
            parser.error("Non-Metalio BSP board unexpectedly enabled a legacy CONFIG_BOARD_TYPE_* symbol.")
    return result


if __name__ == "__main__":
    sys.exit(main())
