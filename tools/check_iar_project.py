#!/usr/bin/env python3
"""Resolve native IAR source/include/linker paths; this is not an EWARM build.

The native project keeps its own hand-written source list, so it silently drifts
from ``CMakeLists.txt`` when a library translation unit is added: the EWARM link
then fails on an undefined symbol while this structural check still passes. The
``--expect-sources`` option closes that gap by requiring every listed library
source to appear in the project.

Usage:
    tools/check_iar_project.py <project.ewp> --device-root DIR --core-root DIR
    tools/check_iar_project.py <project.ewp> ... --expect-sources \
        CMakeLists.txt src/
"""
import argparse
import re
from pathlib import Path
import xml.etree.ElementTree as ET

# The library's own source list lives in `CMakeLists.txt` as `IOLINK_SOURCES`.
SOURCES_BLOCK_RE = re.compile(r"set\(IOLINK_SOURCES(.*?)\n\)", re.DOTALL)
SOURCE_ENTRY_RE = re.compile(r"\$\{CMAKE_CURRENT_SOURCE_DIR\}/(\S+\.c)")


def library_sources(cmake_lists):
    """Return the library sources declared in ``IOLINK_SOURCES``.

    Parsed from the file rather than by globbing ``src/``: the CMake list is the
    single source of truth for what the library archive contains, and a file
    added to the directory but not to the list must not be required here.
    """
    text = Path(cmake_lists).read_text(encoding="utf-8")
    block = SOURCES_BLOCK_RE.search(text)
    if block is None:
        raise ValueError("IOLINK_SOURCES block not found in " + str(cmake_lists))
    return [Path(match) for match in SOURCE_ENTRY_RE.findall(block.group(1))]


def check(project, device_root, core_root, expect_sources=None):
    project = Path(project).resolve()
    roots = {
        "$PROJ_DIR$": project.parent,
        "$STM32_CMSIS_ROOT$": Path(device_root).resolve(),
        "$CMSIS_CORE_ROOT$": Path(core_root).resolve(),
    }
    root = ET.parse(project).getroot()
    source_paths = [element.text for element in root.findall(".//file/name")]
    paths = list(source_paths)
    for option in root.findall(".//option"):
        if option.findtext("name") in ("CCIncludePath2", "AUserIncludes", "IlinkIcfFile"):
            paths.extend(state.text for state in option.findall("state"))
    if not paths:
        raise ValueError("No project inputs")
    resolved = []
    for text in paths:
        if not text:
            raise ValueError("Empty project input")
        normalized = text.replace("\\", "/")
        for variable, location in roots.items():
            normalized = normalized.replace(variable, str(location))
        if "$" in normalized:
            raise ValueError("Unresolved variable: " + text)
        if not Path(normalized).exists():
            raise ValueError("Missing project input: " + normalized)
        resolved.append(Path(normalized))

    if expect_sources is not None:
        missing = []
        for source in library_sources(expect_sources):
            # The project lists library sources relative to $PROJ_DIR$; compare
            # resolved paths so the check does not depend on the spelling.
            wanted = (project.parent / ".." / ".." / ".." / source).resolve()
            if wanted not in {path.resolve() for path in resolved}:
                missing.append(str(source))
        if missing:
            raise ValueError(
                "project is missing library source(s): "
                + ", ".join(sorted(missing))
                + " (add them to the .ewp, or they will not link)"
            )
    return len(paths)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("--device-root", type=Path, required=True)
    parser.add_argument("--core-root", type=Path, required=True)
    parser.add_argument(
        "--expect-sources",
        type=Path,
        metavar="CMAKELISTS",
        help="also require every IOLINK_SOURCES entry to be listed in the project",
    )
    args = parser.parse_args()
    count = check(args.project, args.device_root, args.core_root, args.expect_sources)
    print(
        f"IAR structural paths PASS: {count} inputs resolved; "
        "EWARM compilation is separate"
    )
