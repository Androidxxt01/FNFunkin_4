#!/usr/bin/env python3
"""Patch hxcpp's File.cpp to prevent double ExitGCFreeZone() on write errors.

In pinned FunkinCrew/hxcpp, _hx_std_file_write() uses RAII `hx::AutoGCFreeZone zone;`
and calls `file_error("file_write", f->name)` when fwrite() fails. Because
file_error() calls `hx::ExitGCFreeZone()` before `hx::Throw(err)`, C++ stack
unwinding then invokes `~AutoGCFreeZone()`, calling `hx::ExitGCFreeZone()` a
second time and aborting with `Critical Error: GCFree Zone mismatch` (SIGILL).
"""
import pathlib
import sys

OLD_FILE_ERROR = (
    "static void file_error(const char *msg, String inName)\n"
    "{\n"
    "   hx::ExitGCFreeZone();\n"
)
NEW_FILE_ERROR = (
    "static void file_error(const char *msg, String inName)\n"
    "{\n"
    "   hx::TryExitGCFreeZone();\n"
)

OLD_WRITE_ERR = (
    "         HANDLE_FINTR(f->io,file_write_again);\n"
    '         file_error("file_write",f->name);\n'
)
NEW_WRITE_ERR = (
    "         HANDLE_FINTR(f->io,file_write_again);\n"
    "         zone.close();\n"
    '         file_error("file_write",f->name);\n'
)


def patch(path: pathlib.Path) -> bool:
    source = path.read_text(encoding="utf-8")
    changed = False

    if NEW_FILE_ERROR not in source:
        if OLD_FILE_ERROR not in source:
            print(f"file_error pattern not found in {path}", file=sys.stderr)
            return False
        source = source.replace(OLD_FILE_ERROR, NEW_FILE_ERROR, 1)
        changed = True

    if NEW_WRITE_ERR not in source:
        if OLD_WRITE_ERR not in source:
            print(f"file_write error pattern not found in {path}", file=sys.stderr)
            return False
        source = source.replace(OLD_WRITE_ERR, NEW_WRITE_ERR, 1)
        changed = True

    if changed:
        path.write_text(source, encoding="utf-8")
        print(f"patched: {path}")
    else:
        print(f"already patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: patch_hxcpp.py <hxcpp root dir>", file=sys.stderr)
        return 2

    root = pathlib.Path(sys.argv[1])
    target = root / "src" / "hx" / "libs" / "std" / "File.cpp"
    if not target.is_file():
        print(f"missing file: {target}", file=sys.stderr)
        return 1

    return 0 if patch(target) else 1


if __name__ == "__main__":
    raise SystemExit(main())
