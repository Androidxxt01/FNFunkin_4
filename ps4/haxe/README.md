# PS4 Haxe demo

This is the smallest possible "real Haxe on PS4" milestone:

* Haxe 4.3.7 + the exact `hxcpp` commit pinned in `hmm.json`
  (`0376e9b19af9a4d91f9d9afc131a358467856a10`)
* compiled for `x86_64-pc-freebsd12-elf` with the OpenOrbis toolchain
* native `SceVideoOut` rendering and `ScePad` input exposed to Haxe through
  C++ externs
* blue background with a moving square; pressing **X** changes the square
  colour; pressing **Options** exits
* writes `/data/funkin/log.txt` from Haxe using `sys.io.File`

No engine code is replaced. The only hxcpp addition is
`toolchain/ps4-toolchain.xml`, which teaches hxcpp how to invoke the
OpenOrbis cross compiler and linker.

## Build

Requirements:

* OpenOrbis PS4 toolchain `v0.5.4` (`OO_PS4_TOOLCHAIN`)
* Haxe 4.3.7 + Neko 2.4.1
* `clang` / `ld.lld` in `PATH`
* hxcpp checked out at the pinned commit, with
  `toolchain/ps4-toolchain.xml` copied in, and registered with
  `haxelib dev hxcpp <path>`

Then:

```sh
export OO_PS4_TOOLCHAIN=/path/to/OpenOrbis/PS4Toolchain
make all          # PKG
make elf          # ELF only (skips PkgTool.Core)
```

The CI workflow `.github/workflows/ps4-haxe.yml` performs all of the above and
uploads the PKG as the `ps4-haxe` artifact.

## Layout

| Path | Purpose |
| --- | --- |
| `src/Main.hx` | Haxe demo + extern declarations |
| `native/ps4_native.cpp` | SceVideoOut framebuffer + ScePad + libc shims |
| `native/ps4_native.h` | C prototypes used by the externs |
| `native/xlocale.h` | tiny shim for hxcpp's `Sys.cpp` |
| `toolchain/ps4-toolchain.xml` | hxcpp toolchain definition |
