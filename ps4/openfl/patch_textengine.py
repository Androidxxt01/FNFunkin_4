#!/usr/bin/env python3
"""Patch OpenFL's TextEngine linux default-font branch for PS4.

PS4 inherits the `linux` Haxe define (hxcpp needs it), so OpenFL's
TextEngine.getDefaultFont() takes the linux branch and launches `fc-match`
through sys.io.Process for _sans/_serif/_typewriter. The PS4 app sandbox has
no fontconfig and no fork(); the first TextField (Flixel's splash) died in
hxcpp's Process.cpp child branch ("Command not found : f", exit(1)).

With the `ps4` define, that branch now registers the default names through
findFont() instead. Lime's font backend is stubbed on PS4 (PS4Font.cpp), so
lime_font_load_file() returns null without opening a file or spawning a
process.
"""
import pathlib
import sys

LINUX_HEADER = "\t\t\t#elseif linux\n"
OLD_HEAD = LINUX_HEADER + '\t\t\t__defaultFonts.set("_sans",\n'
OLD_TAIL = "\t\t\t#elseif android\n"
PS4_BLOCK = (
    LINUX_HEADER
    + "\t\t\t#if ps4\n"
    "\t\t\t// PS4: no fontconfig and no fork() in the sandbox. Lime's font\n"
    "\t\t\t// backend is stubbed on this target, so findFont() returns null\n"
    "\t\t\t// without opening a file.\n"
    '\t\t\t__defaultFonts.set("_sans", new DefaultFontSet(findFont("Noto Sans Regular")));\n'
    '\t\t\t__defaultFonts.set("_serif", new DefaultFontSet(findFont("Noto Serif Regular")));\n'
    '\t\t\t__defaultFonts.set("_typewriter", new DefaultFontSet(findFont("Noto Mono")));\n'
    "\t\t\t#else\n"
)


def patch(path: pathlib.Path) -> bool:
    source = path.read_text(encoding="utf-8")
    if PS4_BLOCK in source:
        print(f"already patched: {path}")
        return True
    start = source.find(OLD_HEAD)
    if start < 0:
        return False
    end = source.find(OLD_TAIL, start + len(OLD_HEAD))
    if end < 0:
        return False
    linux_block = source[start + len(LINUX_HEADER) : end]
    patched = source[:start] + PS4_BLOCK + linux_block + "\t\t\t#end\n" + source[end:]
    path.write_text(patched, encoding="utf-8")
    print(f"patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: patch_textengine.py <TextEngine.hx|root dir> ...", file=sys.stderr)
        return 2

    targets = []
    for arg in sys.argv[1:]:
        candidate = pathlib.Path(arg)
        if candidate.is_file():
            targets.append(candidate)
        elif candidate.is_dir():
            for found in candidate.glob("**/TextEngine.hx"):
                if found.parts[-4:] == ("openfl", "text", "_internal", "TextEngine.hx"):
                    targets.append(found)
        else:
            print(f"missing path: {candidate}", file=sys.stderr)
            return 2

    if not targets:
        print("TextEngine.hx not found", file=sys.stderr)
        return 1
    if not all(patch(path) for path in targets):
        print("TextEngine.hx: linux fc-match block not found", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
