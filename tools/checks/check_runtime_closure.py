#!/usr/bin/env python3
"""Prove that the code both runtimes share links without the legacy UI.

Takes a finished build directory and follows, from every shared object file,
each undefined symbol to the object in main/ that defines it. Includes cannot
show this: a header may be declared in sysmgmt/ and implemented in ui/. Symbols
in turn cannot show virtual calls, so the headers of those layers are refused too.

    python tools/checks/check_runtime_closure.py build/470-reader
"""

import argparse
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SHARED = (
    "assets/",
    "boards/common/bus/",
    "boards/common/display/frontlight.cc",
    "boards/common/input/",
    "boards/common/power/",
    "boards/common/sensor/",
    "boards/common/storage/",
    "infra/",
    "sysmgmt/",
)
# Start-up and preferences of the legacy firmware.
LEGACY = ("sysmgmt/application.cc", "sysmgmt/storage/user_config.cc")

FORBIDDEN = re.compile(r'^\s*#\s*include\s+"(ui/[^"]+|boards/common/board/[^"]+)"', re.MULTILINE)


def shared(source):
    return source.startswith(SHARED) and source not in LEGACY


def objects(build):
    """Source below main/ -> object file, and the nm of the compiler in use."""
    found, nm = {}, None
    for entry in json.loads((build / "compile_commands.json").read_text(encoding="utf-8")):
        source = Path(entry["file"]).resolve()
        if not source.is_relative_to(ROOT / "main"):
            continue
        command = entry.get("arguments") or shlex.split(entry["command"])
        found[source.relative_to(ROOT / "main").as_posix()] = Path(entry["directory"]) / command[command.index("-o") + 1]
        nm = nm or command[0].rsplit("-", 1)[0] + "-gcc-nm"  # understands objects made for LTO
    return found, nm


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=Path)
    build = parser.parse_args().build.resolve()
    files, nm = objects(build)
    if not files or shutil.which(nm) is None:
        sys.exit(f"cannot read the objects of {build} with {nm}")

    defined, needed = {}, {}
    for source, path in files.items():
        if not path.exists():
            sys.exit(f"missing object, build first: {path}")
        lines = subprocess.run([nm, "-C", path], check=True, capture_output=True, text=True).stdout.splitlines()
        for line in lines:
            fields = line.split(maxsplit=2) if line[:1].strip() else ["", *line.split(maxsplit=1)]
            if len(fields) != 3:
                continue
            _, kind, name = fields
            if kind == "U":
                needed.setdefault(source, set()).add(name)
            elif kind.isupper():
                defined.setdefault(name, set()).add(source)

    checked = [source for source in files if shared(source)]
    if "sysmgmt/power/power_lifecycle.cc" not in checked:
        sys.exit("the shared sources have moved; update SHARED")
    problems = []
    for source in sorted(checked):
        for name in sorted(needed.get(source, ())):
            owners = defined.get(name, set())
            if owners and not any(shared(owner) for owner in owners):
                problems.append(f"main/{source}: {name}\n    is only in main/{min(owners)}")
    for path in sorted((ROOT / "main").rglob("*")):
        source = path.relative_to(ROOT / "main").as_posix()
        if path.suffix in {".h", ".hpp", ".c", ".cc"} and shared(source):
            text = path.read_text(encoding="utf-8")
            problems += [f"main/{source}: includes {name}" for name in FORBIDDEN.findall(text)]
    if problems:
        print("\n".join(problems))
    print(f"Runtime closure: {'FAIL' if problems else 'PASS'} ({len(checked)} shared sources, {len(problems)} escapes)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
