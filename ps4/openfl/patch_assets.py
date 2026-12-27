#!/usr/bin/env python3
"""Guard OpenFL's Assets.getBitmapData() ASTC check against null context3D.

FunkinCrew's OpenFL fork checks `openfl.Lib.current.stage.context3D.isASTCSupported()`
unconditionally in `Assets.getBitmapData()`. On software-rendered targets like
PS4 (Cairo), `stage.context3D` is null, which throws `Null Object Reference` on
the first `FlxG.assets.getBitmapData()` / `Assets.getBitmapData()` call.
"""
import pathlib
import sys

OLD_CHECK = (
    '\t\tif ((allowCompressedTextures || haxe.io.Path.extension(id) == "astc") '
    '&& openfl.Lib.current.stage.context3D.isASTCSupported())\n'
)
NEW_CHECK = (
    '\t\tif ((allowCompressedTextures || haxe.io.Path.extension(id) == "astc") '
    '&& openfl.Lib.current != null && openfl.Lib.current.stage != null '
    '&& openfl.Lib.current.stage.context3D != null '
    '&& openfl.Lib.current.stage.context3D.isASTCSupported())\n'
)


def patch(path: pathlib.Path) -> bool:
    source = path.read_text(encoding="utf-8")
    if NEW_CHECK in source:
        print(f"already patched: {path}")
        return True
    if OLD_CHECK not in source:
        return False
    path.write_text(source.replace(OLD_CHECK, NEW_CHECK, 1), encoding="utf-8")
    print(f"patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: patch_assets.py <Assets.hx|root dir> ...", file=sys.stderr)
        return 2

    targets = []
    for arg in sys.argv[1:]:
        candidate = pathlib.Path(arg)
        if candidate.is_file():
            targets.append(candidate)
        elif candidate.is_dir():
            for found in candidate.glob("**/Assets.hx"):
                if found.parts[-3:] == ("openfl", "utils", "Assets.hx"):
                    targets.append(found)
        else:
            print(f"missing path: {candidate}", file=sys.stderr)
            return 2

    if not targets:
        print("openfl/utils/Assets.hx not found", file=sys.stderr)
        return 1
    if not all(patch(path) for path in targets):
        print("Assets.hx: context3D.isASTCSupported() check not found", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
