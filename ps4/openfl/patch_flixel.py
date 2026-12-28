#!/usr/bin/env python3
"""Patch Flixel's PS4Mapping.getID() so L2 and R2 map to LEFT_TRIGGER/RIGHT_TRIGGER.

Without these two cases in PS4Mapping.getID(), FlxGamepad.firstJustPressedID()
and firstJustReleasedID() return NONE for L2/R2, so ControlsMenu cannot detect
L2 or R2 when remapping buttons.
"""
import pathlib
import sys

OLD_BLOCK = (
    "\t\t\tcase PS4ID.L1: LEFT_SHOULDER;\n"
    "\t\t\tcase PS4ID.R1: RIGHT_SHOULDER;\n"
)
NEW_BLOCK = (
    "\t\t\tcase PS4ID.L1: LEFT_SHOULDER;\n"
    "\t\t\tcase PS4ID.R1: RIGHT_SHOULDER;\n"
    "\t\t\tcase PS4ID.L2: LEFT_TRIGGER;\n"
    "\t\t\tcase PS4ID.R2: RIGHT_TRIGGER;\n"
)


def patch(path: pathlib.Path) -> bool:
    source = path.read_text(encoding="utf-8")
    if NEW_BLOCK in source:
        print(f"already patched: {path}")
        return True
    if OLD_BLOCK not in source:
        return False
    path.write_text(source.replace(OLD_BLOCK, NEW_BLOCK, 1), encoding="utf-8")
    print(f"patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: patch_flixel.py <haxelib root dir>", file=sys.stderr)
        return 2

    root = pathlib.Path(sys.argv[1])
    if not root.is_dir():
        print(f"missing path: {root}", file=sys.stderr)
        return 2

    targets = [
        p for p in root.glob("**/PS4Mapping.hx")
        if p.parts[-3:] == ("gamepad", "mappings", "PS4Mapping.hx")
    ]
    if not targets:
        print("PS4Mapping.hx not found", file=sys.stderr)
        return 1
    if not all(patch(p) for p in targets):
        print("PS4Mapping.hx: L1/R1 cases not found", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
