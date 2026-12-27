#!/usr/bin/env python3
"""Append exported Lime assets and manifests to an OpenOrbis pkg.gp4 file."""

import os
import pathlib
import sys
import xml.etree.ElementTree as ET


INCLUDE_DIRS = ("assets", "manifest")
INCLUDE_ROOT_FILES = ("do NOT readme.txt", "LICENSE.md", "CHANGELOG.md")


def ensure_dir_chain(rootdir_elem: ET.Element, parts: tuple[str, ...]) -> None:
    current = rootdir_elem
    for part in parts:
        found = None
        for child in current.findall("dir"):
            if child.get("targ_name") == part:
                found = child
                break
        if found is None:
            found = ET.SubElement(current, "dir", {"targ_name": part})
        current = found


def collect_files(assets_dir: pathlib.Path) -> list[tuple[str, str]]:
    entries: list[tuple[str, str]] = []

    for dirname in INCLUDE_DIRS:
        subdir = assets_dir / dirname
        if not subdir.is_dir():
            continue
        for path in sorted(subdir.rglob("*")):
            if path.is_file():
                rel = path.relative_to(assets_dir).as_posix()
                entries.append((rel, str(path.resolve())))

    for filename in INCLUDE_ROOT_FILES:
        file_path = assets_dir / filename
        if file_path.is_file():
            entries.append((filename, str(file_path.resolve())))

    return entries


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: add_gp4_assets.py <pkg.gp4> <exported_bin_dir>", file=sys.stderr)
        return 2

    gp4_path = pathlib.Path(sys.argv[1])
    assets_dir = pathlib.Path(sys.argv[2])

    if not gp4_path.is_file():
        print(f"missing gp4 file: {gp4_path}", file=sys.stderr)
        return 2
    if not assets_dir.is_dir():
        print(f"missing assets dir: {assets_dir}", file=sys.stderr)
        return 2

    entries = collect_files(assets_dir)
    if not entries:
        print(f"no assets or manifests found in {assets_dir}", file=sys.stderr)
        return 1

    tree = ET.parse(gp4_path)
    root = tree.getroot()

    files_elem = root.find("files")
    if files_elem is None:
        files_elem = ET.SubElement(root, "files", {"img_no": "0"})

    rootdir_elem = root.find("rootdir")
    if rootdir_elem is None:
        rootdir_elem = ET.SubElement(root, "rootdir")

    existing_targets = {
        elem.get("targ_path") for elem in files_elem.findall("file") if elem.get("targ_path")
    }

    added = 0
    for targ_path, orig_path in entries:
        if targ_path in existing_targets:
            continue
        ET.SubElement(
            files_elem,
            "file",
            {
                "targ_path": targ_path,
                "orig_path": orig_path,
            },
        )
        parent_parts = pathlib.PurePosixPath(targ_path).parent.parts
        if parent_parts and parent_parts != (".",):
            ensure_dir_chain(rootdir_elem, parent_parts)
        existing_targets.add(targ_path)
        added += 1

    ET.indent(tree, space="  ")
    tree.write(gp4_path, encoding="utf-8", xml_declaration=True)
    print(f"Added {added} asset/manifest entries to {gp4_path} from {assets_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
