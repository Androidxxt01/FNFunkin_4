# PS4 Port — Progresso

## Objetivo atual

Compilar **Haxe de verdade** (não C++ simulando Haxe) para PS4 usando o
`hxcpp` exato fixado em `hmm.json` e o toolchain OpenOrbis, gerando um PKG que:

1. desenha fundo azul + quadrado em movimento;
2. muda a cor do quadrado ao apertar **X**;
3. grava `/data/funkin/log.txt`;
4. é publicado pelo workflow `ps4-haxe` como artefato `ps4-haxe`.

## O que já funciona

- `ps4/hello`: compila no Actions, gera PKG e rodou no console.
- `ps4/haxe`:
  - Haxe 4.3.7 + Neko 2.4.1 + hxcpp no commit
    `0376e9b19af9a4d91f9d9afc131a358467856a10` (o mesmo de `hmm.json`).
  - Toolchain customizado `toolchain/ps4-toolchain.xml` para hxcpp:
    - compilador: `clang++ --target=x86_64-pc-freebsd12-elf`
    - linker: `ld.lld -m elf_x86_64 -pie --script link.x ... crt1.o`
    - libs: `-lc -lkernel -lc++ -lc++abi -lm -lpthread -ldl`
      `-lSceVideoOut -lScePad -lSceUserService -lSceNet`
  - Runtime inteiro do hxcpp (GC Immix, threads POSIX, TLS, `String`,
    `sys.io.File`, `sys.FileSystem`, `Process`, `Socket`, etc.) compila e
    linka para PS4. O ELF final tem ~2.6 MiB.
  - Bindings nativos C++ para `SceVideoOut` (framebuffer duplo) e `ScePad`
    (X / Options), chamados por `extern` do Haxe via `@:native`.
  - `create-fself` gera `eboot.bin` a partir do ELF (validado localmente com
    `qemu-x86_64`).
  - Escrita de log feita pelo próprio Haxe (`sys.io.File.append` em
    `/data/funkin/log.txt`), com criação de `/data/funkin` via
    `sys.FileSystem.createDirectory`.
  - **CI verde:** workflow `PS4 Haxe Demo` (`47794609783`) gerou o PKG
    `IV0000-FNFN00002_00-HAXEPS4000000000.pkg` (6.4 MiB, magic `7f 43 4e 54`,
    Content ID correto com 36 caracteres) e publicou o artefato `ps4-haxe`.

## O que falhou / precisou de correção

1. **Commit do hxcpp não vem no clone padrão.** É preciso
   `git fetch origin <sha>` antes do checkout.
2. **`libc++` da OpenOrbis esconde declarações POSIX** quando o clang usa
   `-std=c++11`. Corrigido com `-D_POSIX_C_SOURCE=200809L` e `-D_GNU_SOURCE`.
3. **`vasprintf` / `nanosleep` / `localtime_r`** não apareciam sem os macros
   acima.
4. **`localtime_r` / `gmtime_r` não existem na libc da PS4.** Foram
   implementados em `native/ps4_native.cpp` em cima de `localtime`/`gmtime`.
5. **`__cxa_thread_atexit_impl` não existe na libc da PS4.** Stub seguro
   fornecido; destrutores `thread_local` do hxcpp são ignorados.
6. **`Sys.cpp` do hxcpp inclui `<xlocale.h>`**, que a PS4 não tem. Shim
   `native/xlocale.h` incluindo `<locale.h>`.
7. **`Sys.cpp` caía em `#error Unknow system string`.** Corrigido definindo
   `-DNEKO_LINUX` no compilador (o build define `linux` só vale para o
   hxcpp; não chega ao pré-processador).
8. **Símbolos `sce*` não linkavam.** Adicionadas as libs de sistema PS4.
   `libc.a` também puxa `sceNetGetDnsInfo`, por isso `-lSceNet`.
9. **`PkgTool.Core` é .NET Core 3.0 e precisa de `libssl1.1`.** O workflow
   instala o `.deb` antigo e define
   `DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1`, igual ao hello.
10. **Content ID precisa ter exatamente 36 caracteres.** O primeiro valor
    tinha 35 e o `PkgTool.Core` abortava com
    `Content ID must be 36 characters long`. Corrigido para
    `IV0000-FNFN00002_00-HAXEPS4000000000`.

## Próximo passo (requer console)

O build e o empacotamento estão concluídos. Falta validar no PS4:

1. Baixar o artefato `ps4-haxe` da run `47794609783` (ou da última run verde).
2. Instalar `IV0000-FNFN00002_00-HAXEPS4000000000.pkg` no console.
3. Abrir o app e conferir:
   - fundo azul (`0, 0, 160`);
   - quadrado branco andando da esquerda para a direita;
   - **X** alterna o quadrado entre branco e laranja;
   - **Options** encerra o app;
   - `/data/funkin/log.txt` existe e contém as linhas
     `=== FNF PS4 Haxe demo boot ===`, `ps4_init ok` e os eventos de X/exit.

Se algum item falhar, a próxima ação é coletar `log.txt` e/ou o output do
console e ajustar `native/ps4_native.cpp`.

## Observações

- O alvo `make elf` permite validar toda a compilação/linkagem sem rodar o
  `PkgTool.Core` (que é x86_64/.NET e não roda no host Termux aarch64).
- `make all` gera o PKG no CI (x86_64).
- O host local consegue rodar `create-fself`/`create-gp4` via
  `qemu-x86_64`, mas não o `PkgTool.Core`.
