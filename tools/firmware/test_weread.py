#!/usr/bin/env python3
"""Host smoke test using real libweread and the same cJSON as the firmware."""
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "external/libweread/libweread"
IKB = ROOT / "external/inkbook/libs/ikb"
APP = ROOT / "main/business/weread"
JSON = ROOT / "managed_components/espressif__cjson/cJSON"


def main():
    if not (JSON / "cJSON.c").exists():
        raise SystemExit("Build 470-reader first to install managed_components.")
    with tempfile.TemporaryDirectory() as tmp:
        flags = ["-DWR_WITH_IKB=1"] + [
            "-I" + str(p) for p in (LIB / "include", LIB / "src", LIB / "src/core", IKB / "include", JSON, APP)
        ]
        sources = sorted((LIB / "src").rglob("*.c")) + sorted((IKB / "src").rglob("*.c")) + [JSON / "cJSON.c"]
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", *flags, "-c", *sources], cwd=tmp, check=True)
        exe = Path(tmp) / "smoke"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", *flags,
                        APP / "weread_library.cc", APP / "weread_reading.cc", Path(__file__).with_suffix(".cc").resolve(),
                        *Path(tmp).glob("*.o"), "-lz", "-o", exe], cwd=tmp, check=True)
        subprocess.run([exe], cwd=tmp, check=True)


if __name__ == "__main__":
    main()
