#!/usr/bin/env python3
"""Host C11 (-Wframe-larger-than=512) + ASan/UBSan test for minimal_system_provider + ibreader + real BSP profiles."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INKBOOK = ROOT / "external/inkbook"
IBREADER = ROOT / "external/ibreader"
BSP_INC = ROOT / "components/eink_bsp/include"
BSP_BOARDS = ROOT / "components/eink_bsp/boards"


def find_host_cc() -> str:
    for candidate in (os.environ.get("CC"), "/usr/bin/cc", "clang", "gcc", "cc"):
        if not candidate:
            continue
        resolved = Path(candidate) if os.path.isabs(candidate) else (
            Path(found) if (found := shutil.which(candidate)) else None
        )
        if resolved and resolved.is_file() and os.access(resolved, os.X_OK):
            lower = resolved.name.lower()
            if not any(tok in lower for tok in ("esp", "xtensa", "riscv", "arm-none")):
                return str(resolved)
    raise RuntimeError("No native host C compiler found")


def main() -> None:
    cc = find_host_cc()
    strict_c11 = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wshadow"]
    san_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-O1"]

    inc_flags = [
        f"-I{BSP_INC}",
        f"-I{ROOT / 'main'}",
        f"-I{INKBOOK / 'libs/ikb/include'}",
        f"-I{IBREADER / 'libs/reader/include'}",
        f"-I{IBREADER / 'libs/pal/include'}",
        f"-I{IBREADER / 'libs/ui/include'}",
        f"-I{IBREADER / 'apps/reader'}",
        "-U", "ESP_PLATFORM",
    ]

    provider_src = ROOT / "main/ui/minimal/minimal_system_provider.c"

    with tempfile.TemporaryDirectory(prefix="eink-minimal-ui-test-") as tmp_str:
        tmp = Path(tmp_str)

        # Pass 1: Non-sanitized strict C11 + 512 B stack frame check (exact production stack budget)
        subprocess.run(
            [
                cc, *strict_c11, "-O2", "-Wframe-larger-than=512",
                *inc_flags, "-c", str(provider_src), "-o", str(tmp / "prov_framecheck.o"),
            ],
            cwd=tmp,
            check=True,
        )
        print("Stack-frame check: PASS (minimal_system_provider.c < 512 B/fn in pure C11 -O2)")

        # Pass 2: ASan + UBSan build & run against real BSP board profiles + real ibreader + inkbook
        obj_files = []

        # Compile minimal_system_provider.c under ASan+UBSan + strict C11
        prov_obj = tmp / "minimal_system_provider.o"
        subprocess.run(
            [cc, *strict_c11, *san_flags, *inc_flags, "-c", str(provider_src), "-o", str(prov_obj)],
            cwd=tmp,
            check=True,
        )
        obj_files.append(prov_obj)

        # Compile all 3 real board_profile.c files with distinct symbol aliases
        for board_name in ("metalio_eink4_plus", "metalio_eink4", "generic_s3_spi_epd"):
            prof_src = BSP_BOARDS / board_name / "board_profile.c"
            prof_obj = tmp / f"profile_{board_name}.o"
            subprocess.run(
                [
                    cc, *strict_c11, *san_flags, *inc_flags,
                    f"-Dbsp_board_get_profile=bsp_profile_{board_name}",
                    "-c", str(prof_src), "-o", str(prof_obj),
                ],
                cwd=tmp,
                check=True,
            )
            obj_files.append(prof_obj)

        # Compile real inkbook + ibreader + builtin font
        core_sources = (
            sorted((INKBOOK / "libs/ikb/src").glob("*.c"))
            + sorted((IBREADER / "libs/reader/src").glob("*.c"))
            + sorted((IBREADER / "libs/ui/src").glob("*.c"))
            + [IBREADER / "apps/reader/font_builtin.c"]
        )
        for idx, src in enumerate(core_sources):
            obj = tmp / f"core_{idx}_{src.stem}.o"
            subprocess.run(
                [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *san_flags, *inc_flags,
                 "-c", str(src), "-o", str(obj)],
                cwd=tmp,
                check=True,
            )
            obj_files.append(obj)

        # Compile test harness
        test_src = Path(__file__).with_suffix(".c").resolve()
        test_obj = tmp / "test_minimal_ui.o"
        subprocess.run(
            [cc, *strict_c11, *san_flags, *inc_flags, "-c", str(test_src), "-o", str(test_obj)],
            cwd=tmp,
            check=True,
        )
        obj_files.append(test_obj)

        exe = tmp / "test_minimal_ui"
        subprocess.run(
            [cc, *san_flags, *[str(o) for o in obj_files], "-lz", "-lm", "-o", str(exe)],
            cwd=tmp,
            check=True,
        )
        subprocess.run([str(exe)], cwd=tmp, check=True)


if __name__ == "__main__":
    main()
