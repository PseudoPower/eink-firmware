#!/usr/bin/env python3
"""Check main's layer boundaries, eink_bsp zero-reverse-dependency isolation,
main/ board/display macro ratchet, CartOS runtime boundaries, and host pure C11/C++20 BSP header syntax."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess


SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hh", ".hxx"}
INCLUDE = re.compile(r'^[\t ]*#[\t ]*include[\t ]+([^\n]+)', re.MULTILINE)
RAW_SCREEN_LOAD = re.compile(r'\blv_(?:screen|scr)_load(?:_anim)?\s*\(')
LAYERS = {"boards", "infra", "business", "sysmgmt", "ui", "assets"}
SDK_MACROS = {
    "FT_FREETYPE_H": "freetype/freetype.h",
    "FT_ADVANCES_H": "freetype/ftadvanc.h",
    "FT_MODULE_H": "freetype/ftmodapi.h",
}

BOARD_DISPLAY_MACRO = re.compile(r'\b(?:CONFIG_BOARD_TYPE_\w+|CONFIG_DISPLAY_BACKEND_\w+)\b')
BSP_FORBIDDEN_SOURCE_MACRO = re.compile(
    r'\b(?:CONFIG_METALIO_\w+|CONFIG_PRODUCT_\w+|CONFIG_BOARD_TYPE_\w+|CONFIG_DISPLAY_BACKEND_\w+)\b'
)
BSP_FORBIDDEN_BUILD_TOKEN = re.compile(
    r'\b(?:CONFIG_)?(?:METALIO|PRODUCT|BOARD_TYPE|DISPLAY_BACKEND)_\w+'
)
BSP_FORBIDDEN_MAIN_PATH = re.compile(r'(?<![A-Za-z0-9_])main(?:/|\\)')
BSP_FORBIDDEN_INCLUDE_PART = re.compile(
    r'^(?:lvgl|esp_lvgl|esp_lv_|ikb_|ibr_|weread|wr_|nvs|esp_wifi|esp_http|esp_bt|nimble|esp_nimble)',
    re.IGNORECASE,
)
BSP_FORBIDDEN_CMAKE_DEP = re.compile(
    r'\b(?:lvgl|lvgl__lvgl|esp_lvgl_port|esp_lvgl_adapter|nvs_flash|'
    r'esp_wifi|esp_http_client|esp_http_server|esp-wifi-connect|esp-ml307|'
    r'inkbook|ibreader|libweread|weread-app)\b'
)
CARTOS_FORBIDDEN_CMAKE_PATH = re.compile(
    r'(?<![A-Za-z0-9_.-])(?:main(?:/|\\))?(?:ui|business)(?![A-Za-z0-9_.-])'
)


def strip_c_comments(text):
    """Strip C/C++ comments while preserving string literals and line counts."""
    return re.sub(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*',
        lambda m: "\n" * m[0].count("\n") if m[0].startswith("/") else m[0],
        text,
        flags=re.DOTALL,
    )


def strip_hash_comments(text):
    """Strip Kconfig/CMake '#' line comments while preserving string literals and newlines."""
    return re.sub(
        r'"(?:\\.|[^"\\])*"|#[^\n]*',
        lambda m: "" if m[0].startswith("#") else m[0],
        text,
    )


def compiler_includes(root, databases):
    """Read include search order, including generated headers, from existing builds."""
    sources = {}
    all_dirs = {}
    configurations = {}
    for database in databases:
        entries = json.loads(database.read_text(encoding="utf-8"))
        for entry in entries:
            source = Path(entry["file"])
            directory = Path(entry["directory"])
            if not source.is_absolute():
                source = directory / source
            source = source.resolve()
            if not source.is_relative_to(root / "main"):
                continue
            command = entry.get("command", "")
            if not command:
                command = " ".join('"' + arg + '"' if " " in arg else arg for arg in entry["arguments"])
            names = tuple(match[1] or match[2] for match in re.finditer(
                r'(?:^|\s)(?:-I|-isystem)\s*(?:"([^"]+)"|([^\s]+))', command))
            key = directory, names
            if key not in configurations:
                dirs = {}
                for name in names:
                    path = Path(name)
                    if not path.is_absolute():
                        path = directory / path
                    path = path.resolve()
                    dirs[path] = None
                    all_dirs[path] = None
                configurations[key] = tuple(dirs)
            sources[source] = configurations[key]
    return sources, tuple(all_dirs)


def boundary(source, target):
    """Return a rule name only for dependencies needing explicit ownership."""
    origin, dependency = source.parts[0], target.parts[0]
    if origin == "infra" and dependency in {"business", "sysmgmt", "ui"}:
        return "infra_upper_layer"
    if origin == "business" and dependency == "ui":
        return "business_ui"
    if origin == "boards" and dependency in {"business", "sysmgmt", "ui"}:
        return "board_assembly"
    if origin == "sysmgmt" and dependency == "ui":
        return "system_presentation"
    if source.parts[:2] == ("ui", "common") and target.parts[:2] in {
        ("ui", "apps"), ("ui", "home")
    }:
        return "common_application"
    if source.parts[:3] == ("ui", "common", "runtime") and target == Path("ui/application_ui.h"):
        return "runtime_registration"
    return None


def check_eink_bsp(root):
    """Enforce zero-reverse-dependency isolation for components/eink_bsp/ (0 exceptions)."""
    bsp_dir = root / "components/eink_bsp"
    main_dir = root / "main"
    external_dir = root / "external"
    errors = []
    if not bsp_dir.is_dir():
        return [f"{bsp_dir.relative_to(root).as_posix()}: missing eink_bsp component directory"], 0, 0

    src_files = sorted(p for p in bsp_dir.rglob("*") if p.is_file() and p.suffix in SOURCE_SUFFIXES)
    for path in src_files:
        rel = path.relative_to(root).as_posix()
        text = strip_c_comments(path.read_text(encoding="utf-8-sig"))
        for match in INCLUDE.finditer(text):
            operand = match[1].strip()
            line = text.count("\n", 0, match.start()) + 1
            location = f"{rel}:{line}"
            literal = re.fullmatch(r'([<"])([^>"\n]+)[>"]', operand)
            if not literal:
                errors.append(f"{location}: eink_bsp unsupported include expression: {operand}")
                continue
            quoted, name = literal[1] == '"', literal[2].replace("\\", "/")
            parts = Path(name).parts
            resolved_local = (path.parent / name).resolve() if quoted else None
            is_internal_bsp = (
                (resolved_local is not None and resolved_local.is_relative_to(bsp_dir) and resolved_local.is_file())
                or ((bsp_dir / name).resolve().is_relative_to(bsp_dir) and (bsp_dir / name).is_file())
                or ((bsp_dir / "include" / name).resolve().is_relative_to(bsp_dir) and (bsp_dir / "include" / name).is_file())
            )
            if resolved_local is not None and resolved_local.is_relative_to(main_dir):
                errors.append(f"{location}: eink_bsp forbidden include into main/: {name}")
                continue
            if resolved_local is not None and resolved_local.is_relative_to(external_dir):
                errors.append(f"{location}: eink_bsp forbidden include into external/: {name}")
                continue
            if not is_internal_bsp:
                if parts and (parts[0] == "main" or parts[0] in LAYERS):
                    errors.append(f"{location}: eink_bsp forbidden main/ layer include: {name}")
                    continue
                if parts and parts[0] == "external":
                    errors.append(f"{location}: eink_bsp forbidden external/ include: {name}")
                    continue
                if quoted and ".." in parts and resolved_local is not None and not resolved_local.is_relative_to(bsp_dir):
                    errors.append(f"{location}: eink_bsp relative include escapes component boundary: {name}")
                    continue
            if any(BSP_FORBIDDEN_INCLUDE_PART.match(part) for part in parts):
                errors.append(f"{location}: eink_bsp forbidden upper-layer/network/storage include: {name}")
                continue
        for match in BSP_FORBIDDEN_SOURCE_MACRO.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel}:{line}: eink_bsp forbidden product/board macro: {match[0]}")

    build_files = sorted(
        p for p in bsp_dir.rglob("*")
        if p.is_file() and (p.name in {"Kconfig", "CMakeLists.txt"} or p.suffix == ".cmake")
    )
    for path in build_files:
        rel = path.relative_to(root).as_posix()
        text = strip_hash_comments(path.read_text(encoding="utf-8-sig"))
        for match in BSP_FORBIDDEN_BUILD_TOKEN.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel}:{line}: eink_bsp forbidden product/board symbol: {match[0]}")
        for match in BSP_FORBIDDEN_MAIN_PATH.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel}:{line}: eink_bsp forbidden reference to main/: {match[0]}")
        if path.name != "Kconfig":
            for match in BSP_FORBIDDEN_CMAKE_DEP.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append(f"{rel}:{line}: eink_bsp forbidden CMake dependency: {match[0]}")

    return errors, len(src_files), len(build_files)


def check_board_macro_ratchet(main_dir, main_files, policy):
    """Ensure CONFIG_BOARD_TYPE_* and CONFIG_DISPLAY_BACKEND_* in main/ never increase."""
    errors = []
    ratchet = policy.get("board_macro_ratchet")
    if not isinstance(ratchet, dict) or not ratchet.get("reason") or not isinstance(ratchet.get("files"), dict):
        return ["dependency_boundaries.json must define board_macro_ratchet with reason and files"], 0, 0, 0
    limits = ratchet["files"]
    counts = {}
    for path in main_files:
        rel = path.relative_to(main_dir).as_posix()
        text = strip_c_comments(path.read_text(encoding="utf-8-sig"))
        matches = BOARD_DISPLAY_MACRO.findall(text)
        if matches:
            counts[rel] = len(matches)
            if rel not in limits:
                errors.append(
                    f"main/{rel}: unexpected board/display macro ({len(matches)} occurrence(s)); "
                    "use bsp_board_get_profile()/bsp_has_cap()/bsp_display_caps_t instead"
                )
            elif len(matches) > limits[rel]:
                errors.append(
                    f"main/{rel}: board/display macro count increased ({len(matches)} > limit {limits[rel]}); "
                    "ratchet forbids additions"
                )
    for rel, limit in sorted(limits.items()):
        if not isinstance(limit, int) or limit <= 0:
            errors.append(f"board_macro_ratchet: invalid limit {limit!r} for main/{rel}")
            continue
        actual = counts.get(rel, 0)
        if actual == 0:
            errors.append(
                f"stale board_macro_ratchet entry: main/{rel} (limit {limit}, actual 0); remove the cleared entry"
            )
    total_actual = sum(counts.values())
    total_limit = sum(v for v in limits.values() if isinstance(v, int) and v > 0)
    return errors, total_actual, total_limit, len(counts)


def find_host_compiler(candidates):
    """Locate a native host C/C++ compiler, ignoring ESP-IDF cross-compilers."""
    for candidate in candidates:
        resolved = Path(candidate) if os.path.isabs(candidate) else (
            Path(found) if (found := shutil.which(candidate)) else None
        )
        if resolved is None or not resolved.is_file() or not os.access(resolved, os.X_OK):
            continue
        lower = resolved.name.lower()
        if any(token in lower for token in ("esp", "xtensa", "riscv", "arm-none")):
            continue
        return str(resolved)
    return None


def check_eink_bsp_headers_host(root):
    """Compile-check every components/eink_bsp/include/*.h in pure Host C11 and C++20."""
    include_dir = root / "components/eink_bsp/include"
    headers = sorted(include_dir.glob("*.h")) if include_dir.is_dir() else []
    if not headers:
        return ["components/eink_bsp/include: no public BSP headers found for host syntax check"], 0

    host_cc = find_host_compiler(("/usr/bin/cc", "clang", "gcc", "cc"))
    host_cxx = find_host_compiler(("/usr/bin/c++", "clang++", "g++", "c++"))
    if not host_cc or not host_cxx:
        return [f"host C/C++ compiler not found for eink_bsp header check (cc={host_cc}, cxx={host_cxx})"], len(headers)

    c11_cmd = [
        host_cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wshadow", "-Wconversion",
        "-U", "ESP_PLATFORM", "-I", str(include_dir), "-fsyntax-only", "-x", "c", "-",
    ]
    cxx20_cmd = [
        host_cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
        "-U", "ESP_PLATFORM", "-I", str(include_dir), "-fsyntax-only", "-x", "c++", "-",
    ]

    units = [(h.name, f'#include "{h.name}"\n#include "{h.name}"\n') for h in headers]
    units.append(("combined", "".join(f'#include "{h.name}"\n' for h in headers)))

    errors = []
    for label, snippet in units:
        for lang, cmd in (("C11", c11_cmd), ("C++20", cxx20_cmd)):
            proc = subprocess.run(cmd, input=snippet, text=True, capture_output=True)
            if proc.returncode != 0:
                detail = (proc.stderr or proc.stdout).strip()
                errors.append(f"eink_bsp host {lang} syntax check failed ({label}):\n{detail}")
    return errors, len(headers)


def check_license_assets(root):
    """Fail if removed proprietary/MiSans assets reappear or required license files are missing."""
    errors = []
    skip_dirs = {".git", "build"}

    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = Path(dirpath).relative_to(root)
        if rel_dir.parts and rel_dir.parts[0] in skip_dirs:
            dirnames[:] = []
            continue
        dirnames[:] = [d for d in dirnames if d not in skip_dirs]
        for fname in filenames:
            if fname == "ft6336u_v04_app.bin":
                errors.append(
                    f"{(rel_dir / fname).as_posix()}: forbidden proprietary FocalTech binary ft6336u_v04_app.bin"
                )

    for scope_name in ("tools", "main"):
        scope = root / scope_name
        if not scope.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(scope):
            rel_dir = Path(dirpath).relative_to(root)
            for name in list(dirnames) + list(filenames):
                if "misans" in name.lower():
                    errors.append(
                        f"{(rel_dir / name).as_posix()}: forbidden Xiaomi MiSans asset/file under {scope_name}/"
                    )

    required_docs = (
        "THIRD_PARTY_LICENSES.md",
        "LICENSES/LGPL-3.0.txt",
        "LICENSES/GPL-3.0.txt",
        "LICENSES/OFL-1.1.txt",
    )
    for rel in required_docs:
        doc = root / rel
        if not doc.is_file() or doc.stat().st_size == 0:
            errors.append(f"{rel}: required license/compliance document is missing or empty")

    return errors, len(required_docs)


def _is_cartos_forbidden_main_layer(path, name, quoted, main_dir):
    """Return True if an include in runtimes/cartos/main/ references main/ui/ or main/business/."""
    parts = Path(name).parts
    if parts and parts[0] in {"ui", "business"}:
        return True
    if len(parts) >= 2 and parts[:2] in {("main", "ui"), ("main", "business")}:
        return True
    if quoted:
        resolved_local = (path.parent / name).resolve()
        if resolved_local.is_relative_to(main_dir / "ui") or resolved_local.is_relative_to(main_dir / "business"):
            return True
    return False


def _classify_cartos_bsp_private(path, name, quoted, root, bsp_dir, bsp_include_dir):
    """Return components/eink_bsp-relative path if an include reaches private BSP headers."""
    parts = Path(name).parts
    if quoted:
        resolved_local = (path.parent / name).resolve()
        if resolved_local.is_relative_to(bsp_dir) and not resolved_local.is_relative_to(bsp_include_dir):
            return resolved_local.relative_to(bsp_dir).as_posix()
    bsp_cand = (bsp_dir / name).resolve()
    if bsp_cand.is_relative_to(bsp_dir) and not bsp_cand.is_relative_to(bsp_include_dir) and (
        bsp_cand.is_file() or (len(parts) >= 2 and parts[0] == "boards" and (bsp_dir / "boards" / parts[1]).is_dir())
    ):
        return bsp_cand.relative_to(bsp_dir).as_posix()
    root_cand = (root / name).resolve()
    if root_cand.is_relative_to(bsp_dir) and not root_cand.is_relative_to(bsp_include_dir):
        return root_cand.relative_to(bsp_dir).as_posix()
    if parts and parts[0] == "drivers":
        return name
    if len(parts) >= 3 and parts[:2] == ("components", "eink_bsp") and parts[2] in {"drivers", "boards", "soc"}:
        return Path(*parts[2:]).as_posix()
    return None


def check_cartos_runtime(root, policy):
    """Enforce runtimes/cartos/ boundaries: zero UI/business/board-macro leaks and ratcheted private BSP includes."""
    root = root.resolve()
    cartos_dir = (root / "runtimes/cartos").resolve()
    cartos_main_dir = cartos_dir / "main"
    main_dir = (root / "main").resolve()
    bsp_dir = (root / "components/eink_bsp").resolve()
    bsp_include_dir = bsp_dir / "include"
    errors = []

    if not cartos_main_dir.is_dir():
        return [f"{cartos_main_dir.relative_to(root).as_posix()}: missing runtimes/cartos/main directory"], 0, 0, 0, 0

    bsp_private = policy.get("cartos_runtime_bsp_private")
    if (not isinstance(bsp_private, dict) or not bsp_private.get("reason")
            or not isinstance(bsp_private.get("includes"), dict)):
        return ["dependency_boundaries.json must define cartos_runtime_bsp_private with reason and includes"], 0, 0, 0, 0

    allowed_private = set()
    for source, targets in bsp_private["includes"].items():
        if not isinstance(targets, list) or not targets or any(not isinstance(t, str) or not t for t in targets):
            errors.append(f"cartos_runtime_bsp_private: invalid target list for runtimes/cartos/main/{source}")
            continue
        for target in targets:
            allowed_private.add((source, target))
    used_private = set()

    src_files = sorted(p for p in cartos_main_dir.rglob("*") if p.is_file() and p.suffix in SOURCE_SUFFIXES)
    for path in src_files:
        rel = path.relative_to(cartos_main_dir).as_posix()
        rel_root = path.relative_to(root).as_posix()
        text = strip_c_comments(path.read_text(encoding="utf-8-sig"))
        for match in BOARD_DISPLAY_MACRO.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel_root}:{line}: runtimes/cartos forbidden board/display macro: {match[0]}")
        for match in INCLUDE.finditer(text):
            operand = match[1].strip()
            line = text.count("\n", 0, match.start()) + 1
            location = f"{rel_root}:{line}"
            literal = re.fullmatch(r'([<"])([^>"\n]+)[>"]', operand)
            if not literal:
                if operand in SDK_MACROS:
                    continue
                errors.append(f"{location}: runtimes/cartos unsupported include expression: {operand}")
                continue
            quoted, name = literal[1] == '"', literal[2].replace("\\", "/")
            if _is_cartos_forbidden_main_layer(path, name, quoted, main_dir):
                errors.append(f"{location}: runtimes/cartos forbidden main/ui or main/business include: {name}")
                continue
            bsp_target = _classify_cartos_bsp_private(path, name, quoted, root, bsp_dir, bsp_include_dir)
            if bsp_target is not None:
                key = (rel, bsp_target)
                if key not in allowed_private:
                    errors.append(
                        f"{location}: runtimes/cartos forbidden private eink_bsp include: {bsp_target}; "
                        "use public components/eink_bsp/include/bsp_*.h headers"
                    )
                else:
                    used_private.add(key)

    for source, target in sorted(allowed_private - used_private):
        errors.append(
            f"unused cartos_runtime_bsp_private exception: runtimes/cartos/main/{source} -> {target}; "
            "remove the stale entry"
        )

    skip_cmake_dirs = {"managed_components", "build", ".git"}
    cmake_files = sorted(
        p for p in cartos_dir.rglob("*")
        if p.is_file()
        and (p.name == "CMakeLists.txt" or p.suffix == ".cmake")
        and not any(part in skip_cmake_dirs for part in p.relative_to(cartos_dir).parts)
    )
    for path in cmake_files:
        rel_root = path.relative_to(root).as_posix()
        text = strip_hash_comments(path.read_text(encoding="utf-8-sig"))
        for match in BOARD_DISPLAY_MACRO.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel_root}:{line}: runtimes/cartos forbidden board/display macro: {match[0]}")
        for match in CARTOS_FORBIDDEN_CMAKE_PATH.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{rel_root}:{line}: runtimes/cartos forbidden main/ui or main/business path: {match[0]}")

    return errors, len(src_files), len(cmake_files), len(used_private), len(allowed_private)


def check(root, databases=()):
    root = root.resolve()
    main = root / "main"
    files = sorted(p for p in main.rglob("*") if p.suffix in SOURCE_SUFFIXES)
    by_name = {}
    for path in files:
        by_name.setdefault(path.name, []).append(path)
    source_dirs, all_dirs = compiler_includes(root, databases)
    search_cache = {}
    unresolved = []
    macro_count = 0
    policy = json.loads((root / "tools/checks/dependency_boundaries.json").read_text(encoding="utf-8"))
    allowed = {}
    for rule, group in policy["exceptions"].items():
        for source, targets in group["includes"].items():
            for target in targets:
                allowed[source, target] = {"rule": rule, "reason": group.get("reason")}
    used = set()
    errors = []
    edges = 0
    for path in files:
        source = path.relative_to(main)
        text = strip_c_comments(path.read_text(encoding="utf-8-sig"))
        if source.as_posix() != "infra/tasks/task_create.cc":
            for match in re.finditer(r'\bxTaskCreate(?:PinnedToCoreWithCaps|PinnedToCore|WithCaps)?\s*\(', text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append(f"main/{source.as_posix()}:{line}: dynamic tasks must use FirmwareCreateTask")
        if (source != Path("ui/common/runtime/screen_common_nav.cc") and
                source.parts[:4] != ("ui", "common", "drawing", "adapter")):
            for match in RAW_SCREEN_LOAD.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append(f"main/{source.as_posix()}:{line}: load screens through the shared navigation API")
        for match in INCLUDE.finditer(text):
            operand = match[1].strip()
            location = f"main/{source.as_posix()}:{text.count(chr(10), 0, match.start()) + 1}"
            literal = re.fullmatch(r'([<"])([^>"\n]+)[>"]', operand)
            if literal:
                quoted, name = literal[1] == '"', literal[2]
            elif operand in SDK_MACROS:
                quoted, name = False, SDK_MACROS[operand]
                macro_count += 1
            else:
                errors.append(f"{location}: unsupported include expression: {operand}")
                continue
            target = None
            if quoted and (path.parent / name).is_file():
                target = (path.parent / name).resolve()
            if target is None and (main / name).is_file() and Path(name).parts[0] in LAYERS:
                target = (main / name).resolve()
            if target is None:
                dirs = source_dirs.get(path, all_dirs)
                key = dirs, name
                if key not in search_cache:
                    search_cache[key] = next(((directory / name).resolve() for directory in dirs
                                              if (directory / name).is_file()), None)
                target = search_cache[key]
            if target is None:
                candidates = [p for p in by_name.get(Path(name).name, []) if p.as_posix().endswith("/" + name)]
                if len(candidates) == 1:
                    target = candidates[0]
                elif len(candidates) > 1:
                    errors.append(f"{location}: ambiguous project include: {name}; supply compile_commands.json")
                    continue
            if target is None:
                if Path(name).parts[0] in LAYERS or (quoted and name.startswith(("./", "../"))):
                    errors.append(f"{location}: unresolved project include: {name}")
                else:
                    unresolved.append(f"{location}: {name}")
                continue
            if not target.is_relative_to(main):
                continue
            edges += 1
            relative = target.relative_to(main)
            if target.name.endswith("_priv.h") and not path.is_relative_to(target.parent):
                errors.append(f"{location}: private header outside its owner: {relative.as_posix()}")
            rule = boundary(source, relative)
            if rule:
                key = source.as_posix(), relative.as_posix()
                exception = allowed.get(key)
                if rule in {"infra_upper_layer", "business_ui", "runtime_registration"} or exception is None:
                    errors.append(f"{location}: {rule}: {relative.as_posix()}")
                elif exception.get("rule") != rule or not exception.get("reason"):
                    errors.append(f"{location}: exception must identify its rule and owner")
                else:
                    used.add(key)
    for source, target in sorted(set(allowed) - used):
        errors.append(f"unused dependency exception: {source} -> {target}; remove the stale entry")

    bsp_errors, bsp_src_count, bsp_build_count = check_eink_bsp(root)
    ratchet_errors, ratchet_actual, ratchet_limit, ratchet_files = check_board_macro_ratchet(main, files, policy)
    header_errors, header_count = check_eink_bsp_headers_host(root)
    license_errors, license_doc_count = check_license_assets(root)
    cartos_errors, cartos_src_count, cartos_cmake_count, cartos_bsp_priv_used, cartos_bsp_priv_limit = (
        check_cartos_runtime(root, policy)
    )
    errors.extend(bsp_errors)
    errors.extend(ratchet_errors)
    errors.extend(header_errors)
    errors.extend(license_errors)
    errors.extend(cartos_errors)

    stats = {
        "files": len(files),
        "edges": edges,
        "exceptions": len(used),
        "unresolved": unresolved,
        "macros": macro_count,
        "bsp_src_count": bsp_src_count,
        "bsp_build_count": bsp_build_count,
        "ratchet_actual": ratchet_actual,
        "ratchet_limit": ratchet_limit,
        "ratchet_files": ratchet_files,
        "header_count": header_count,
        "license_doc_count": license_doc_count,
        "cartos_src_count": cartos_src_count,
        "cartos_cmake_count": cartos_cmake_count,
        "cartos_bsp_priv_used": cartos_bsp_priv_used,
        "cartos_bsp_priv_limit": cartos_bsp_priv_limit,
    }
    return errors, stats


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--compile-commands", type=Path, action="append", default=[])
    parser.add_argument("--show-unresolved", action="store_true", help="list unresolved external/toolchain headers")
    args = parser.parse_args()
    root = args.root.resolve()
    databases = args.compile_commands or [path for board in ("470", "397")
                                         if (path := root / "build" / board / "compile_commands.json").is_file()]
    errors, stats = check(root, databases)
    if errors:
        print("\n".join(errors))
        return 1
    print(f"Dependency boundaries: PASS ({stats['files']} files, {stats['edges']} project includes, "
          f"{stats['exceptions']} assembly exceptions, {stats['macros']} known SDK macro includes)")
    print(f"eink_bsp isolation: PASS ({stats['bsp_src_count']} C/C++/header files, "
          f"{stats['bsp_build_count']} Kconfig/CMake files, 0 exceptions)")
    print(f"Board/display macro ratchet: PASS ({stats['ratchet_actual']}/{stats['ratchet_limit']} occurrences "
          f"across {stats['ratchet_files']} files)")
    print(f"eink_bsp host headers: PASS ({stats['header_count']} headers checked in pure C11 + C++20)")
    print(f"License/asset compliance: PASS (0 ft6336u binaries, 0 MiSans files, "
          f"{stats['license_doc_count']} license docs verified)")
    print(f"CartOS runtime boundaries: PASS ({stats['cartos_src_count']} C/C++/header files, "
          f"{stats['cartos_cmake_count']} CMake files, "
          f"{stats['cartos_bsp_priv_used']}/{stats['cartos_bsp_priv_limit']} private eink_bsp includes)")
    print(f"Unresolved external/toolchain includes: {len(stats['unresolved'])} (outside boundary coverage)")
    if args.show_unresolved:
        print("\n".join(stats["unresolved"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
