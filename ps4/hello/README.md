# PS4 Hello World

Minimal PlayStation 4 homebrew sample for the FNF PS4 port, based on the
`hello_world` sample from the
[OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain).

It prints a hello world message, waits two seconds with `sceKernelUsleep`, and
then loops forever. The build produces a fake PKG ready for a homebrew-enabled
PS4.

- **Title ID**: `FNFN00001`
- **Content ID**: `IV0000-FNFN00001_00-HELLOWORLD000000`

## Requirements

- Linux or macOS with `clang` and `ld.lld`
- The official OpenOrbis toolchain release, with `OO_PS4_TOOLCHAIN` pointing at
  its root (`.../OpenOrbis/PS4Toolchain`)
- The release tarball's `samples/hello_world` assets (`libc.prx`,
  `libSceFios2.prx`, `right.sprx`, `icon0.png`), which the Makefile copies into
  this project at build time
- On distributions newer than Ubuntu 20.04, `PkgTool.Core` (a bundled .NET Core
  3.0 application) also needs the legacy `libssl1.1` runtime. The CI workflow
  installs it; see `.github/workflows/ps4-hello.yml`.

## Building

```sh
export OO_PS4_TOOLCHAIN=/path/to/OpenOrbis/PS4Toolchain
# Needed on minimal systems without libicu:
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
cd ps4/hello
make
```

The resulting package is
`IV0000-FNFN00001_00-HELLOWORLD000000.pkg`, alongside `eboot.bin`.

```sh
make clean
```
