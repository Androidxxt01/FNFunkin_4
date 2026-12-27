# PS4 Port — Progresso

## Objetivo atual

Compilar Haxe para PS4 com HaxeFlixel, Lime, OpenFL e Flixel fixados em
`hmm.json`, usando o toolchain OpenOrbis, gerando um PKG que:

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

## Estado do CI em 2026-12-07 (branch `ps4-port`)

- Run `47845441703` (commit `a0aa62a`): o passo **Build Lime host
  compiler** falhou em `wayland-scanner: not found`. O workflow passou a
  instalar `libwayland-bin`, `libwayland-dev`, `wayland-protocols` e as
  dependências de X11/GL/áudio antes do build.
- Run `47846585313` (commit `0766a80`): o mesmo passo iniciou o build nativo
  do Lime para o host e ficou mais de 1h40 sem concluir; foi cancelado.
  `haxelib run lime rebuild cpp` compila SDL/EGL/áudio do host e não é
  necessário para gerar o alvo PS4.
- O CLI do Lime carrega `lime.ndll` na inicialização (mesmo para
  `lime build ps4`). A correção é copiar o `lime.ndll` Linux64 da release
  Haxelib `8.3.0` para o checkout fixado em `hmm.json`, em vez de compilar o
  runtime nativo do host. O workflow está sendo ajustado nesse sentido.

## Crash de inicialização (run 47795278266)

- O ELF `out/Main` é `ET_DYN`, com o primeiro segmento `LOAD` em VMA `0`.
  Como o eboot foi carregado em `0x400000`, resolvi os PCs subtraindo `0x400000`.
- Símbolos do backtrace original: `LocalAllocator::AttachThread` (`0x8840a`),
  `LocalAllocator` (`0x87f04`), `hx::InitAlloc` (`0x86783`),
  `hx::SetTopOfStack` (`0x86875`), `main` (`0x16732`) e
  `__libc_start_main` (`0x10c661`).
- O PC `0x8840a` é o retorno da chamada a `pthread_mutex_lock` em
  `LocalAllocator::AttachThread`, durante `mReadyForCollect.Set()`
  (`hxcpp/src/hx/gc/Immix.cpp:5844`). O fluxo é
  `HxSemaphore::Set()` → `HxMutex::Lock()` → `pthread_mutex_lock()`. A falha
  acontece na implementação de mutex da libkernel, ao acessar estado nulo do
  mutex; hxcpp usa essa sincronização de GC por padrão mesmo neste demo, que
  não cria threads. O caminho POSIX de `HxMutex` também não interrompe o fluxo
  quando `pthread_mutex_init` falha (`mValid` é guardado, mas `Lock()` não o
  consulta), deixando essa chamada vulnerável a um mutex não inicializado.
- Correção: definir `HXCPP_SINGLE_THREADED_APP` para este app. Isso desativa a
  barreira/semaforização de GC entre threads na criação do alocador, sem pular
  a inicialização do GC nem mascarar o acesso inválido. O demo executa seu
  Haxe e I/O de forma síncrona e não cria threads.
- `-debug` agora mantém DWARF no artifact. O primeiro build de diagnóstico
  (`47832860020`) confirmou as linhas e o call site; o build corrigido
  (`47833735688`) passou e publicou ELF com `.debug_info`, `.debug_line` e
  `.symtab` no artifact `ps4-haxe`.
- O endereço dos PCs muda entre builds: no ELF corrigido, os símbolos de
  `AttachThread`, `LocalAllocator`, `InitAlloc`, `SetTopOfStack` e `main` ficam
  em `0xbcd80`, `0xbc6a0`, `0xb9a90`, `0xb9c80` e `0x22f10`, respectivamente.
  Esses são os endereços do ELF (VMA); não são PCs de um novo crash.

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

## Mudança de direção: HaxeFlixel e backend Lime

A validação no console já confirmou que Haxe, vídeo e controle funcionam no
demo hxcpp. A meta agora é substituir o demo mínimo por um app HaxeFlixel que
desenhe um sprite e o mova pelo controle. Áudio está fora deste ciclo.

- Removido `HXCPP_SINGLE_THREADED_APP`; o demo mínimo inclui um smoke test
  com `sys.thread.Thread` e `sys.thread.Lock` para exercitar pthread/GC real.
- O smoke test passou no CI em `47842262747`: compilou, empacotou e publicou
  o PKG com a definição single-thread removida.
- O crash anterior veio de declarar atributos pthread musl como estruturas de
  32 bits, enquanto o ABI PS4 usa atributos opacos pointer-sized. O cabeçalho
  `native/openorbis_pthread_abi.h` corrige os tipos antes de incluir
  `pthread.h`.
- Backend Lime 8.3.0 em `ps4/lime`: EGL/Piglet, janela, eventos de controle,
  diretórios e I/O básico. O workflow aplica o patch sobre o commit Lime de
  `hmm.json`, instala as dependências HMM (omitindo apenas hxcpp, já preparado
  pelo passo que busca o SHA fixado não anunciado pelo remoto) e compila o demo
  `ps4/flixel`. O install de dependências passou; a execução parou porque o
  checkout Git não inclui `lime.ndll`, exigido pela CLI Lime no host. Em vez de
  compilar o runtime nativo do host, o workflow passa a copiar o `lime.ndll`
  Linux64 da release Haxelib 8.3.0 para `ndll/Linux64` do checkout.
- Demo `ps4/flixel`: `FlxGame` desenha fundo azul e sprite branco, movido pelas
  setas do controle. O áudio continua desabilitado/fora do escopo.
- **Módulos e libs do Piglet.** O backend inclui `<orbis/Pigletv2VSH.h>`
  (o nome correto no toolchain; `PigletVSH.h` não existe). Em runtime, o app
  carrega do sandbox, em `/<sandbox>/common/lib/`:
  `libScePigletv2VSH.sprx` e `libScePrecompiledShaders.sprx`, via
  `sceKernelLoadStartModule`. O sample `samples/piglet` do OpenOrbis linka:
  `-lSceShellCoreUtil -lSceSysmodule -lSceSystemService -lScePigletv2VSH`
  `-lScePrecompiledShaders -lSceRtc` (além de `-lc -lkernel -lc++`). EGL/GLES2
  vêm dessas libs do Piglet; o app também usa `SceVideoOut`, `ScePad`,
  `SceUserService` e `SceNet`. O system service é carregado com
  `sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE)`.
  As dependências transitivas dos sprx ainda precisam ser confirmadas no
  console.

## Compilação estática do Lime no app (2026-12-07)

- O Lime nativo não é mais compilado como biblioteca separada nem pelo
  `lime rebuild cpp` do host. As fontes de `project/Build.xml` do checkout
  fixado são importadas para o `Build.xml` do app com `@:buildXml` em
  `ps4/flixel/src/Main.hx`:
  `<import name="${PS4_LIME_PROJECT}/project/Build.xml" />`, e o alvo `haxe`
  inclui os grupos `lime`, `native-toolkit-glad`, `native-toolkit-zlib` e
  `native-toolkit-lzma`.
- `STATIC_LINK` entra como macro de C++ no `<compiler id="ps4">`, não como
  define do hxcpp: definir `static_link` troca o `haxelink` para `ar` e omite
  `__main__`, deixando o app sem `main()`. Com a macro, o `haxelink` continua
  `exe`, o alvo inclui `__main__` e o `CFFIPrime.h` registra cada prim em
  `hx_register_prim` (init estático) em vez de carregar `lime.ndll`.
- O `<import>` também traz o alvo `default` do Lime (`<target id="lime"/>`),
  que substituiria o `default` do hxcpp. O `Main.hx` redefine
  `<target id="default"><target id="haxe" /></target>` logo após o import.
- `ps4/lime/lime-8.3.0.patch` foi estendido:
  - `unless="ps4"` em cairo, efsw, freetype, harfbuzz, ogg, opus, dr_libs,
    openal, pixman e SDL;
  - `-DLIME_OPENGL_GL` com `unless="ps4"` (o define `linux=1` deixava o
    caminho desktop ativo) e `-DLIME_OPENGL_GLES2` na seção `ps4`;
  - `-Iinclude` trocado por `-I${NATIVE_TOOLKIT_PATH}/../include`, porque
    flags relativas não são rebaseadas para o diretório do grupo;
  - `-I${NATIVE_TOOLKIT_PATH}` na seção `ps4` para `<stb/stb_image.h>`;
  - `PS4Font.cpp` (stub de FreeType) e `PS4Audio.cpp` (stubs dos cinco
    decoders) adicionados à seção `ps4`;
  - `glad/src/gl.c` com `unless="ps4"` e `gles2.c` com `if="... || ps4"`;
  - `OpenGLBindings.cpp` inclui `<orbis/Pigletv2VSH.h>` antes de
    `<EGL/egl.h>` (o `__PIGLET__` define `OrbisPglWindow` em `eglplatform.h`)
    e `gladLoadGLES2` usa `eglGetProcAddress`.
- `PS4Platform.hx` passou a definir `ps4` (minúsculo, usado nas condições do
  `Build.xml`), `PS4_LIME_PROJECT`, `NATIVE_TOOLKIT_PATH` absoluto,
  `NATIVE_DIR` e `OO_PS4_TOOLCHAIN`.
- O checkout fixado traz `tools/tools.n` pré-compilado sem `PS4Platform`; o
  workflow roda `haxe tools.hxml` em `tools/` depois de copiar o backend.
  O `hmm install` grava as dependências em um repositório local
  `$RUNNER_TEMP/ps4-deps/.haxelib`, então o workflow exporta `HAXELIB_PATH`
  para esse diretório e registra `lime` e `hxcpp` como `dev` ali; sem isso o
  `haxe tools.hxml` não enxerga `hxp` e o `lime build` não enxerga
  `flixel`/`openfl`.
- O `ps4.ndll` do host é copiado da release Haxelib 8.3.0 só para a CLI
  carregar no startup; ele não entra no app.
- **A CLI não pode usar o `lime.ndll` da release.** O checkout fixado do
  FunkinCrew/lime é 8.3.1 pós-release e a seção Neko de `NativeCFFI.hx` espera
  34 prims que o ndll 8.3.0/8.3.1 não exporta (o primeiro é
  `lime_bytes_write_file`). A solução é `-nocffi`: o `__init__` de
  `CommandLineTools` desliga `CFFI.enabled` e o `CFFI.load` devolve um stub,
  então a CLI roda sem carregar ndll nenhum. O build escreve hxml/Build.xml
  com `sys.io.File`/hxp, não com os prims nativos; binários de asset ficam
  fora deste ciclo.
- **Não declarar `<define name="openfl" />` no `project.xml`.** Um define nu
  vale `"1"` e o `ProjectXMLParser` só grava a versão do haxelib quando o nome
  ainda não existe, então `#if (openfl < version("9.2.2"))` do
  `FlxDefines` quebra com `Invalid version string "1"`. Basta
  `<haxelib name="flixel" />`: o `include.xml` do flixel adiciona `openfl`,
  que por sua vez adiciona `lime`, e o Lime grava `openfl=<versão>`.
- Correções nos stubs: `PS4System.cpp` usa `<system/DisplayMode.h>`,
  `gc_try_blocking`/`gc_try_unblocking` e `sceUserServiceInitialize(nullptr)`
  (o toolchain não define `OrbisUserServiceInitializeParams` nem
  `ORBIS_KERNEL_PRIO_FIFO_LOWEST`).
- Teclas do controle remapeadas para setas/Enter/Esc (`37/39/38/40/13/27`),
  para casar com `FlxG.keys.pressed.LEFT` e afins.
- **Stubs de UI em `PS4System.cpp`.** `ExternalInterface.cpp` chama as
  classes SDL mesmo quando os `.cpp` delas não entram no build.
  `PS4System.cpp` implementa `Clipboard::{GetText,HasText,SetText}`,
  `FileDialog::{OpenDirectory,OpenFile,SaveFile}`,
  `Gamepad`/`Joystick` (`Connect`, `Disconnect`, `GetInstanceID`, GUID/nome,
  eixos/botões/hats, rumble e LED), `KeyCode::{FromScanCode,ToScanCode}` e
  `Touch::{GetDevices,GetDeviceName,GetDeviceType}`. Entrada real continua
  vindo de `PS4Application::pollPad`.
- **Semântica do Build.xml do hxcpp confirmada na fonte.** `<section>` dentro
  de `<files>` não cria grupo novo: todo `<compilerflag>` da seção vale para o
  grupo inteiro, então `-DLIME_OPENGL_GLES2` da seção `ps4` também alcança
  `OpenGLBindings.cpp`. `<import>` resolve caminhos relativos contra o
  diretório do Build.xml importado (`forceRelative`), por isso
  `NATIVE_TOOLKIT_PATH` é absoluto. E `compilerflag` só é lido dentro de
  grupos de arquivos; `-DSTATIC_LINK` fica no `<compiler id="ps4">` do
  `Main.hx`.
- **`LinuxPlatform` troca o objeto do projeto.** O construtor monta um
  projeto `defaults`, faz `defaults.merge(project)` e atribui o resultado ao
  campo `project`. Quem chama `super()` e depois escreve em
  `project.haxedefs` está escrevendo no argumento antigo, não no projeto
  usado pelo build. Foi por isso que o primeiro build real saiu com
  `No specified toolchain`, `obj/linux64` e `g++`: sem `toolchain=ps4` o
  hxcpp caiu no toolchain Linux, sem `ps4` as seções do `Build.xml` do Lime
  ligaram SDL/cairo/freetype e o `-DPS4` do `<compiler>` virou macro de C++.
  `PS4Platform` agora recebe `_project` e escreve em `project` (o campo).
- **`-DPS4` não pode ser macro de C++.** O Flixel gera
  `FlxGamepadMappedInput::PS4(int id)` no C++; com `-DPS4` o preprocessador
  troca o nome por `1` e o build morre em
  `expected unqualified-id before numeric constant`. O guard do
  `OpenGLBindings.cpp` passou a ser `LIME_PS4`, definido só no grupo nativo
  `lime` pela seção `ps4`; o define Haxe `PS4` continua para `#if PS4`.
- O `timeout-minutes` do job subiu para 120 porque o build estático compila
  o runtime do hxcpp, as fontes nativas do Lime e o C++ gerado de
  OpenFL/Flixel na mesma passada.

## Próximos passos

1. **CI:** o toolchain `ps4` finalmente foi usado no run `47921583393`
   (`Using target toolchain: ps4`, clang++, `obj/ps464`). O build compilou
   os ~1215 objetos e parou em um único erro real:
   `PS4Application.cpp` inclui `<bindings/opengl/OpenGLBindings.h>`, que
   mora em `project/src`, não em `project/include`. A seção `ps4` do
   `Build.xml` agora adiciona `-I${NATIVE_TOOLKIT_PATH}/../src`.
2. **O run `48411253870` respondeu o que era o silêncio de ~97 min:** o
   build compilou por ~14 min, imprimiu o erro real e ficou parado até o
   `timeout`. O `HXCPP_EXIT_ON_ERROR` que o Lime define (`""`) não mata o
   processo neste Neko — `Tools.exit` roda na thread de compilação e a
   thread principal continua esperando. Por isso o passo agora roda dentro
   de `timeout 45m` e imprime o log dos shims no fim; um erro aparece em
   ~15 min, não em 3 h.
   O erro real era colisão de typedefs: `PS4Application.cpp` incluía
   `OpenGLBindings.h` (que puxa `glad/gles2.h`) junto de
   `<orbis/Pigletv2VSH.h>` (que puxa `GLES2/gl2ext.h`). Os `PFNGL*PROC` das
   duas árvores têm assinaturas diferentes. `PS4Application.cpp` agora só
   declara `lime::OpenGLBindings::Init()`, e o `OpenGLBindings.cpp` no
   patch inclui apenas `<EGL/egl.h>` no PS4. `-O1` substitui `-O2` para
   acelerar as iterações.
3. **Run `50803763223` (commit `7a5728fd1`):** a colisão de glad sumiu e o
   build chegou ao mbedtls 2.28.2. `entropy_poll.c` falhou em
   `#include <sys/sysctl.h>`: o alvo `x86_64-pc-freebsd12-elf` define
   `__FreeBSD__`, então o mbedtls entrava no caminho BSD de `KERN_ARND`.
   Além disso, `getrandom()`/`getentropy()` do libc do OpenOrbis são stubs
   (`getrandom` sempre retorna -1 com errno `0x4E`) e não há
   `/dev/urandom` no sandbox. Correções:
   - `-DMBEDTLS_NO_PLATFORM_ENTROPY` e `-DMBEDTLS_ENTROPY_HARDWARE_ALT` no
     `<compiler id="ps4">` do `ps4-toolchain.xml` (o bloco FreeBSD inteiro
     fica fora do `#if !defined(MBEDTLS_NO_PLATFORM_ENTROPY)`);
   - `ps4/lime/PS4Entropy.cpp` implementa `mbedtls_hardware_poll` sobre
     `libSceRandom`: carrega `ORBIS_SYSMODULE_RANDOM` (0x00BA) uma vez via
     `sceSysmoduleIsLoaded`/`sceSysmoduleLoadModule` e chama
     `sceRandomGetRandomNumber` em blocos de no máximo 64 bytes;
     `extern "C" int sceRandomGetRandomNumber(void*, size_t)` é declarado à
     mão porque `<orbis/Random.h>` omite os parâmetros; `-lSceRandom` entrou
     no linker; qualquer falha retorna `MBEDTLS_ERR_ENTROPY_SOURCE_FAILED`
     (nada de clock ou valor fixo);
   - o build agora roda em `setsid` e um watcher no log mata o grupo de
     processos (`neko`/haxelib/clang) no primeiro
     `fatal error:`/`error:`/`ld.lld: error:`, em vez de esperar o timeout
     (o run anterior ficou 37 min pendurado depois do erro); guarda de 88
     min dentro de `timeout-minutes: 90`;
   - `HXCPP_COMPILE_CACHE` aponta para `build/ps4/obj/hxcpp-cache`, dentro
     do caminho restaurado/salvo pelo cache. Sem ele o hxcpp ignora o cache
     de conteúdo (`Ignoring compiler cache because HXCPP_COMPILE_CACHE is
     not valid`) e compara mtime, que nunca bate em checkout novo. O passo
     usa `actions/cache/restore@v4` + `actions/cache/save@v4` com
     `if: always()`; `HXCPP_CACHE_MB=0` desliga a poda automática;
   - os shims `clang++`/`ld.lld` gravam o objeto/saída em `.tmp.$$` e
     renomeiam só em sucesso, então um kill no meio da compilação não deixa
     `.o` truncado no cache.
4. **Run `50820144133` (commit `08ef59a69`):** o mbedtls passou, todos os
   ~1200 objetos compilaram e o linker rodou. O erro virou um único símbolo
   indefinido: `__cxa_thread_atexit_impl`, chamado pelo
   `__cxa_thread_atexit` do `libc++abi` por causa do
   `static thread_local ThreadInfoHolder threadHolder` do
   `src/hx/Thread.cpp` do hxcpp. O libc do PS4 não exporta esse símbolo
   (glibc exporta; o `cxa_thread_atexit.cpp.o` do `libc++abi.a` só repassa a
   chamada). `ps4/lime/PS4ThreadAtexit.cpp` implementa o ABI do glibc com
   uma `pthread_key_t`: cada registro empilha `{dtor, obj}` e o destructor
   da key (executado na saída da thread) chama os destructors em LIFO,
   limpando o slot antes para permitir novo registro durante a destruição.
   O fail-fast funcionou: erro às 14:38:01, grupo `setsid` morto e passo
   encerrado com exit 1 às 14:38:02 (antes ficava pendurado).
   A chave do cache salva no fim do run (`ps4-obj-dacaa...`) não batia com
   a chave restaurada (`ps4-obj-a37b...`) porque `hashFiles('ps4/**')`
   passou a incluir `ps4/flixel/build` no passo de save, executado depois
   do build. Agora a chave hasheia só entradas de fonte
   (`hmm.json`, `ps4/lime/**`, `ps4/haxe/**`, `ps4/flixel/src/**`,
   `ps4/flixel/project.xml`, o próprio workflow) e leva sufixo
   `${{ github.run_id }}-${{ github.run_attempt }}`; o restore usa
   `restore-keys` com prefixo do hash das fontes e fallback `ps4-obj-`.
   O save roda sempre (`if: always()`), então caches parciais de builds que
   falharam continuam acumulando objetos para o próximo run.
5. **Run `50826140141` (commit `a11757210`):** build e link verdes. O cache
   foi restaurado do run anterior (`ps4-obj-dacaa...`), só
   `PS4ThreadAtexit.cpp` e o link rodaram: o passo de build levou ~22 s e o
   `ld.lld` terminou com `LD-END 0`, gerando `ApplicationMain`. O save
   gravou `ps4-obj-16f4...-50826140141-1`.
   O passo **Package** falhou só porque `out/` não existia:
   `cp ApplicationMain out/Main: No such file or directory` (a regra
   `$(PROJDIR)/Main` do `Makefile` não criava o diretório). A regra agora
   faz `mkdir -p $(@D)` antes do `cp`.
6. **Run `50828543988` (commit `9fabf74f7`) — CI verde.** O cache foi
   restaurado (`ps4-obj-16f4...-50826140141-1`), o build levou ~20 s
   (`LD-END 0`), `create-fself`, `create-gp4` e `PkgTool.Core pkg_build`
   rodaram, e o artefato `ps4-haxe` (35.887.654 bytes) foi publicado com:
   - `IV0000-FNFN00002_00-HAXEPS4000000000.pkg` — 23.003.136 bytes, magic
     `7f 43 4e 54` (`7fCNT`), Content ID presente;
   - `eboot.bin` — 20.632.768 bytes;
   - `out/Main` — 25.521.216 bytes, ELF `ET_DYN` x86-64 com DWARF.
   O save gravou `ps4-obj-070344...-50828543988-1`.
7. **Console (primeiro boot do PKG do run `50830550958`):** o PKG instala e
   abre, mas o Piglet falha na inicialização:
   `sceCompositorInit failure SystemShared 0x0fa00000 VideoShared 0x20000000
   VideoPrivate 0`, `[PIG]C-pglInitializeLibrary:229 Failed to initialize
   platform layer`, `[PIG]E-eglGetDisplay:684 Out of memory!`,
   `[lime-ps4] Piglet EGL initialization failed: 3000`. Sem contexto, o OpenFL
   falha ao compilar o vertex shader e o app morre com SIGSYS.
   Causa: o pacote OpenOrbis roda com ~768 MiB de memória direta e ~255 MiB
   de memória flexível (orçamento de homebrew, não os GB de um jogo retail;
   ver as notas do port de Ship of Harkinian). A config do sample do OpenOrbis
   pede 250 MiB system shared + 512 MiB video shared = 762 MiB diretos; o
   ELF do app tem ~18 MiB de PT_LOAD (10,3 + 6,1 + 0,6 + 0,56 MiB) já
   mapeados, então `sceCompositorInit` não consegue alocar e `eglGetDisplay`
   devolve `EGL_NO_DISPLAY`.
8. **Fix do Piglet (`PS4Application.cpp` + `ps4/haxe/Makefile`):**
   - ordem do sample do OpenOrbis: `sceSysmoduleLoadModuleInternal`
     (SYSTEM_SERVICE), módulos do sistema (`libSceSysCore`, `libSceMbus`,
     `libSceIpmi`, `libSceSystemService`, `libSceUserService`,
     `libSceAudioOut`, `libScePad`), depois `libScePigletv2VSH.sprx`,
     `libSceShaccVSH.sprx` (compilador GLSL de runtime) e
     `libScePrecompiledShaders.sprx` (opcional). O
     `sceSystemServiceHideSplashScreen` agora roda depois do contexto EGL,
     como no sample.
   - o Piglet de firmware retail não traz o compilador GLSL: o
     `libScePigletv2VSH.sprx` é procurado primeiro no par baixado em
     `/data/self/system/common/lib` (Piglet + Shacc juntos) e depois no
     sandbox (`/<sandbox>/common/lib`); o `libSceShaccVSH.sprx` é procurado
     ao lado do Piglet carregado e depois no outro diretório. Sem ele o
     contexto sobe mas o OpenFL não compila shaders; o log avisa quando não
     encontrou. É preciso copiar o par para `/data/self/system/common/lib`
     se o sandbox não tiver o Shacc.
   - pad: `sceUserServiceInitialize` recebe a struct de prioridade `700`
     (como o port do SoH) em vez de `nullptr`; falhas são logadas e não são
     fatais.
   - config do Piglet: lista de planos tentados em ordem até `eglGetDisplay`
     funcionar — 128+256 MiB diretos, 128+128, 64+128, 64+64 — com
     `maxMappedFlexibleMemory` 128/128/96/64/64 MiB,
     `drawCommandBufferSize` 4/1 MiB, `lcueResourceBufferSize` 4/1 MiB,
     `flags` = `USE_COMPOSITE_EXT | 0x60 | USE_FLEXIBLE_MEMORY` (o flag de
     flexível sai quando o plano não usa essa memória), `processOrder = 1`,
     `unk_0x5C = 2`. Antes de cada plano, checa o maior bloco direto livre
     (`sceKernelAvailableDirectMemorySize`); se não cabe, pula.
   - log em cada etapa com `sceKernelDebugOutText(0, ...)` (e stderr): início,
     handles dos módulos, memória (total direto, maior bloco livre, flexível
     livre), cada config, resultado de `eglGetDisplay`/`eglInitialize`/
     `eglBindAPI`/`eglSwapInterval`/`eglChooseConfig`/
     `eglCreateWindowSurface`/`eglCreateContext`/`eglMakeCurrent`, strings
     GL e hide splash.
   - `eglSwapInterval(dpy, 0)` logo depois do `eglBindAPI` (como o sample);
     `SetVSyncMode` não chama mais `eglSwapInterval(1)` depois do
     `eglMakeCurrent` (há relatos de `eglSwapBuffers` travar com intervalo 1);
     o loop continua o pacing por `frameUsec`.
   - falha é fatal: `MakeWindow` chama `ps4Fatal` (log + `fflush` + `_exit(1)`)
     se o contexto não subir, e `CreateApplication` faz o mesmo se o módulo
     Piglet não carregar. Nenhum shader é compilado sem contexto.
   - `ps4/haxe/Makefile`: `create-fself` agora usa
     `--paid 0x3800000000000035 --authinfo <blob do sample piglet>` (o auth
     info que o flat_z documentou como necessário para o Piglet);
     `param.sfo` com `CATEGORY gde`, `FORMAT obs`, `SYSTEM_VER 1020`, como no
     sample.
9. **Console:** com o PKG `ps4-haxe` gerado, instalar
   `IV0000-FNFN00002_00-HAXEPS4000000000.pkg` e conferir:
   - fundo azul (`0, 0, 160`) e sprite branco;
   - setas do controle movem o sprite;
   - **Options** encerra o app;
   - log em `/data/funkin/log.txt` (o backend Lime ainda precisa gravar o
     mesmo arquivo do demo mínimo).
10. **Console — segundo boot (run `50917238015`, commit `303960f61`):**
    o Piglet sobe de fato (`[lime-ps4] Piglet context ready (EGL 1.4,
    1920x1080)`, `GL_VENDOR=Sony Interactive Entertainment Inc.`,
    `GL_RENDERER=Piglet`, `GL_VERSION=OpenGL ES 2.0 Piglet`), com
    `libScePigletv2VSH.sprx` (handle 45) e `libScePrecompiledShaders.sprx`
    (handle 46) vindos do sandbox. O `libSceShaccVSH.sprx` não existe no
    sandbox nem em `/data/self/system/common/lib` (`failed: 0x80020002` nos
    dois caminhos); o nosso log avisa `libSceShaccVSH.sprx not found ...;
    runtime shader compilation will likely fail`. Logo depois o OpenFL falha
    no primeiro shader: `[openfl.display.Shader] ERROR: Error compiling
    vertex shader ` (mensagem vazia porque o info log veio vazio), o hxcpp
    imprime `Error : [openfl.display.Shader] ERROR: ...` e o processo morre
    com `signal: 12 (SIGSYS)`. A causa do erro de shader e a do SIGSYS
    estão na seção abaixo; o log completo está em `ps4/klog.txt`.

Se algum item falhar, coletar o log e/ou o output do console e ajustar
`ps4/lime/PS4Application.cpp` ou `ps4/haxe/native/ps4_native.cpp`.

## Shader compilation no Piglet: causa e opções

### O que o klog mostra

- O `glCompileShader` existe no `libScePigletv2VSH.sprx` (o `.so` do
  toolchain OpenOrbis exporta `glCompileShader`, `glShaderSource`,
  `glGetShaderInfoLog`, `glGetShaderSource`, `glGetShaderiv`,
  `glShaderBinary` e `glPigletGetShaderBinarySCE`, entre outros). O problema
  não é símbolo ausente: o Piglet retail recusa a compilação e o info log
  sai vazio, então o `Shader.hx` do OpenFL lança `Error compiling vertex
  shader ` sem detalhe.
- O firmware retail não traz o compilador GLSL de runtime: no
  `libScePigletv2VSH.sprx` retail o código do compilador foi removido e o
  `libSceShaccVSH.sprx` é módulo de devkit (flatz, write-up "OpenGL ES
  implementation on the PS4"; OpenOrbis issue #181). A mensagem do próprio
  Piglet é `[PIG]E-pglPlatformShaderCompile:221 - Shader compiler not
  supported!`. Sem o Shacc carregado o contexto EGL/GLES2 funciona, mas
  `glCompileShader` de shaders GLSL em texto falha.

### Por que o processo termina em SIGSYS

- Não é crash do Piglet. O OpenFL lança uma exceção Haxe dentro do `main`
  do hxcpp; o `catch (Dynamic e)` do `HxcppMain.h` imprime `Error : %s` e
  `main` retorna `-1`. O libc do eboot faz `exit(-1)` → `_Exit(-1)` →
  `_exit@plt` (`0xa4d850`), que cai no stub `_exit` do `libkernel_sys.sprx`
  em `0x800003420` (`BrT=0x800003420`, `rip=0x80000342c`). Esse stub executa
  a syscall 0 (`nosys` na tabela PS4), que o kernel responde com `SIGSYS`
  (`signal: 12`, `reason=0xc`, crash report `CE-34878-0`). Os registradores
  confirmam o caminho: `rdi=rbx=0xffffffff` é o `-1` do `exit(-1)` e
  `rax=0` é o número da syscall. O `ps4Fatal` (que chama `_exit(1)`) não
  participa. No console, `_exit`/`exit`/`return` de `main` sempre termina
  assim; ports como o SoH/PS5SX2 encerram com
  `sceSystemServiceLoadExec("exit", ...)` e deixam `_exit` só como fallback.

### Diagnóstico novo (patch Lime)

- `ps4/lime/lime-8.3.0.patch` (em `OpenGLBindings.cpp`, só sob `LIME_PS4`):
  - depois do `gladLoadGLES2` em `OpenGLBindings::Init()`, loga o retorno
    do glad, os ponteiros `glCompileShader`, `glShaderSource`,
    `glGetShaderInfoLog`, `glGetShaderSource`, `glGetShaderiv`,
    `glShaderBinary`, `eglGetProcAddress("glPigletGetShaderBinarySCE")`,
    `GL_NUM_SHADER_BINARY_FORMATS` e `GL_NUM_PROGRAM_BINARY_FORMATS`;
  - em `lime_gl_compile_shader()` (toda chamada do Haxe/OpenFL passa por
    aqui), loga `glGetError` antes e depois, `GL_SHADER_TYPE`,
    `GL_COMPILE_STATUS`, `GL_INFO_LOG_LENGTH`, `GL_SHADER_SOURCE_LENGTH`,
    o texto de `glGetShaderInfoLog` (até 511 bytes), os primeiros 300
    caracteres do `glGetShaderSource` e o `glGetError` depois das consultas;
  - tudo via `sceKernelDebugOutText(0, ...)` + stderr, prefixo `[lime-ps4]`.

### Opções para ter shaders no Piglet

1. **Par devkit 4.74 (Piglet + Shacc) com os patches do flatz.** É o
   caminho que os ports de homebrew usam. Extrair
   `libScePigletv2VSH.sprx` e `libSceShaccVSH.sprx` do PUP de devkit 4.74
   (decrypt para ELF/fSELF), colocar em `sce_module/` do app (ou em
   `/data/self/system/common/lib` num console com HEN que permita carregar
   de lá) e aplicar no Piglet carregado os patches de memória do flatz
   (`SDL_ps4piglet.c`, `flatz/ps4_gl_test`):
   - `base+0x5451F ← {0x31,0xC0,0xFF,0xC0,0x90}` (força o check do
     compilador de runtime a dar 1);
   - `base+0xB2DEC=0`, `base+0xB2DED=0`, `base+0xB2DEE=1`, `base+0xB2E21=1`
     (marca que o compilador de runtime existe);
   - `*(int32_t *)(base+0xB2E24) = shaccModId` (o handle devolvido por
     `sceKernelLoadStartModule` do Shacc).
   Os offsets são do `libScePigletv2VSH.sprx` do PUP 4.74; em outro
   firmware/build seria preciso re-derivar. Nada de binário da Sony entra no
   repositório: o par é colocado no console. Com isso o `glCompileShader`
   do OpenFL passa a funcionar como em qualquer GLES2.
2. **Pré-compilar os shaders offline e carregar com `glShaderBinary`.**
   Sem o par devkit: o Piglet retail aceita binários nativos via
   `glShaderBinary` (formato 0 = PSSL segundo o sample OpenOrbis
   `samples/piglet`, que pega blobs prontos de
   `libScePrecompiledShaders.sprx` com `glShaderBinary(1, &id, 0, blob,
   len)`; no ioQuake3-PS4 o formato visto no console é `0x9270`, e
   `glPigletGetShaderBinarySCE` devolve o formato/estrutura atual — o
   diagnóstico novo imprime se essa função existe e quantos formatos o
   contexto reporta). O trabalho: (a) descobrir o formato exato no console
   (rodando uma vez com Shacc e capturando o retorno de
   `glPigletGetShaderBinarySCE` ou o blob binário dos shaders do OpenFL),
   (b) gerar os blobs dos shaders do OpenFL/Flixel offline, (c) hook no
   Lime/OpenFL para trocar `shaderSource` + `compileShader` por
   `glShaderBinary` quando o binário estiver na tabela. É mais trabalhoso,
   mas não depende de módulo de devkit.
3. **Renderizador GNM em vez do Piglet.** O GNM é o backend nativo do PS4
   e tem ferramentas da comunidade (opengnm, opengnm-psbc SPIR-V→GNM).
   Exigiria trocar o backend gráfico do Lime inteiro (contexto, buffers,
   texturas, shaders, apresentação) — reescrita grande, fora do escopo de
   um patch.
4. **Saída limpa.** Independente dos shaders, trocar o encerramento por
   `sceSystemServiceLoadExec("exit", ...)` (com fallback `_exit`) para não
   deixar o sistema registrar crash `CE-34878-0` quando o app fecha. Para
   falhas fatais (`ps4Fatal`) vale o mesmo.

Enquanto o Shacc não estiver no console, o próximo passo é rodar o PKG do
próximo build com o diagnóstico acima e confirmar no klog o retorno do
`gladLoadGLES2`, os ponteiros das funções GL e o `glGetError`/info log do
`glCompileShader`; o teste também mostra se `glPigletGetShaderBinarySCE`
existe no firmware atual (caminho 2).

## Observações

- O alvo `make elf` permite validar toda a compilação/linkagem sem rodar o
  `PkgTool.Core` (que é x86_64/.NET e não roda no host Termux aarch64).
- `make all` gera o PKG no CI (x86_64).
- O host local consegue rodar `create-fself`/`create-gp4` via
  `qemu-x86_64`, mas não o `PkgTool.Core`.

## Investigação: Cairo/software no PS4 (ciclo sem implementação grande)

### Cairo no OpenFL/Lime

- OpenFL 9.5.0 traz `CairoRenderer` (BETA, `#if lime_cairo`) com os módulos
  `Cairo{Bitmap,BitmapData,DisplayObject,DisplayObjectContainer,Graphics,Shape,SimpleButton,TextField,Tilemap}`;
  `Stage.__createRenderer()` escolhe `CairoRenderer` quando
  `window.context.type == CAIRO`, e `BitmapData.draw()` sob `lime_cairo` usa
  `CairoRenderer` em superfície de imagem (CPU, sem GL).
- Flixel funciona em modo blit: `FlxG.initRenderMethod()` cai em `BLITTING`
  quando `window.context.type` não é OPENGL/OPENGLES/WEBGL; `FlxCamera` usa
  `screen`/`buffer` (`BitmapData`) e `drawPixels`/`copyPixels` chamam
  `buffer.draw(...)` — o parâmetro `shader` é ignorado nesse ramo.
- Lime 8.3.0 já tem o CFFI (`CairoBindings.cpp`: `lime_cairo_image_surface_create`,
  `..._create_for_data`, `..._get_data`, `lime_cairo_surface_flush`, etc.) e
  `include.xml`/`DefineMacro.hx` definem `lime-cairo`/`lime-cffi` no nativo.
  Falta o backend: `NativeWindow.hx` faz `context.type = gl.type` e nunca cria
  `context.cairo` (`RenderContext.cairo` fica nulo); `PS4Application.cpp` só tem
  EGL/Piglet.
- Cairo/pixman/freetype não existem como libs no toolchain OpenOrbis (só headers
  de freetype e `MonoCairo.so`); o Lime os compila do fonte (submódulos
  `project/lib/{cairo,pixman,freetype}` + xmls; o CI já roda
  `git submodule update --init --recursive`). O patch atual desliga
  `LIME_CAIRO`/`LIME_PIXMAN`/`LIME_FREETYPE`/`LIME_HARFBUZZ` com `unless="ps4"`.
  `configs/linux/config.h` só liga FT/pthread/dlsym (sem X11/GL).
- Texto exige FreeType: `PS4Font.cpp` é stub (`Font::face == nullptr`) e
  `CairoTextField` usa `cairo_ft_font_face_create_for_ft_face` sobre `Font::face`;
  é preciso tirar o stub e compilar `src/text/Font.cpp` + freetype/harfbuzz.
- Apresentação: `ps4/haxe/native/ps4_native.cpp` já tem SceVideoOut funcionando
  (2 buffers lineares 1920×1080×4 em memória direta, `sceVideoOutSetBufferAttribute`
  com `0x80000000`, `SubmitFlip` + equeue). Basta copiar o ARGB32 do Cairo
  (stride 7680; B,G,R,A em little-endian) para o backbuffer atual antes do flip.

### Shaders do V-Slice 0.8.7 e o que se perde sem eles

- Classes `funkin.graphics.shaders.*` usadas fora de script: `HSVShader`
  (NoteSprite, FreeplayState, DifficultyStars, Hitbox, Options, Controls),
  `PureColor` (ClearPercentCounter, CapsuleOptionsMenu, Freeplay),
  `GaussianBlurShader` (CapsuleText, SongItemGroup), `StrokeShader` (Freeplay,
  StageOffsetSubState), `Grayscale` (SongMenuItem, StageEditorState), `BlueFade`
  (CharSelect/Freeplay, `ShaderFilter` na câmera), `ScreenWipeShader`
  (LoadingState, `ShaderFilter`), `AngleMask` (Freeplay), `MosaicEffect`
  (Nametag), `LeftMaskShader` (ResultState), `InverseDotsShader` (StageEditor),
  `ColorSwap` (Title), `RuntimeCustomBlendShader` (FunkinCamera), `VFDOverlay`
  (FunkinPreloader).
- Shaders de script (`FlxRuntimeShader`/`.hxc` + `assets/preload/shaders/*.frag`):
  `BuildingEffectShader` (`building.frag`) e os fragmentos `puddle`, `rain`,
  `wiggle`, `pixel`, `customBlend`, `adjustColor`, `grayscale`, `hsv`, `mosaic`,
  `gaussianBlur`, `InverseDots`, carregados por `RuntimePostEffectShader`,
  `RuntimeRainShader`, `WiggleEffectRuntime`, `PuddleShader`, `AdjustColorShader`,
  `WaveShader`, `TextureSwap`, `SserafimShader`, `OverlayBlend`, `MultiplyShader`,
  `DropShadowShader` em scripts de stages/personagens (`limoRide`, `philly*`,
  `mallXmasErect`, `mainStageErect`, `nene-*`, `otis-speaker`, etc.).
- Filtros OpenFL: `ColorMatrixFilter` (RetroCameraFade), `DropShadowFilter`
  (CharSelect), `GlowFilter` (CapsuleText/SongItemGroup), `ShaderFilter`.
- Perda no Cairo: `CairoRenderer`/`CairoDisplayObject` não aplicam `filters` nem
  `shader` (e `CairoBitmap` mantém `colorTransform`/`blendMode` comentados); o
  ramo blit do Flixel ignora `shader`. Viram corte seco/no-op: BlueFade,
  ScreenWipe, blur/glow/outline/mosaic/HSV/ColorSwap/máscaras/inverse-dots,
  RetroCameraFade, filtros de CharSelect/CapsuleText; efeitos `.frag` de
  stage/personagem. `FunkinFilterRenderer` (FunkinSprite.filters) usa
  `FilterRenderer.renderer` (`OpenGLRenderer`) e precisa ser desligado sob Cairo.
  `flixel-animate` (21 arquivos em `source/`) tem filtros GL próprios — testar.
  Sobrevivem bitmap/vetor, alpha, matrix, blend modes do Cairo e colorTransform
  via `BitmapData.draw`.

### Shaders no Piglet retail: caminhos legítimos (fontes)

- OpenOrbis `samples/piglet` (`PigletApplication.cpp`/README): carrega
  `libScePrecompiledShaders.sprx` e usa `glShaderBinary(1, &id, 0, blob, len)`
  com a tabela `scePrecompiledShaderEntries` (`texmap/v_2.254.vert`,
  `texmap/f_2.frag`); não há compilação em runtime.
- OpenOrbis issue #181 ("Shader compiler"): o compilador GLSL de runtime só
  existe em devkit; no retail o Piglet só usa shaders pré-compilados, e
  redistribuir binário da Sony não é aceitável.
- ioQuake3-PS4 (Mayo1970): `glPigletGetShaderBinarySCE` (via
  `eglGetProcAddress`) devolve o container nativo do Piglet (magic `71 bc 91 e8`,
  GLSL embutido + microcódigo) de um shader já compilado; 124 blobs (62
  programas) são capturados offline e carregados no retail com
  `glShaderBinary(1, &sh, format, blob, size)` (formato reportado `0x9270`;
  PacBrew/SDL usa `0`).
- PacBrew/SDL branch `ps4` (`src/video/ps4/SDL_ps4opengles_shaders.*`): shaders
  GLES pré-compilados embutidos no binário.
- Conclusão: não existe compilador GLSL→Piglet aberto; o único caminho retail é
  capturar blobs offline com Shacc e embarcá-los (opções devkit descartadas pelo
  dj). Com Cairo/software não precisamos de shader nenhum no Piglet.

### Saída limpa (feito neste ciclo)

- `ps4/lime/PS4Application.cpp`: novo `ps4ExitCleanly(status)` chama
  `sceSystemServiceLoadExec("exit", nullptr)` (loga e estaciona se retornar);
  `ps4Fatal` usa ele; e um override `extern "C" _Noreturn void _exit(int)`
  interpõe o símbolo de `libkernel_sys` para `libc.a`/hxcpp (`exit` → `_Exit` →
  `_exit`), cobrindo exceção não capturada, quit normal e retorno de `main`.
  Syntax check PS4 (`clang++ --target=x86_64-pc-freebsd12-elf -fsyntax-only`) OK.

## Plano (~20 linhas): Cairo/software → SceVideoOut

1. Ligar Cairo/pixman/freetype no patch (`project/Build.xml`): tirar `unless="ps4"` de `LIME_CAIRO`/`LIME_PIXMAN`/`LIME_FREETYPE`. (1–2 h)
2. Apontar configs/headers para o alvo ps4 (`configs/linux` só liga FT/pthread/dlsym, sem X11/GL). (1 h)
3. Compilar os submódulos C com `clang --target=x86_64-pc-freebsd12-elf`; ajustar pixman SSE2/SSSE3, `HAVE_MMAP`, libm. (2–4 h; risco: C freestanding, +4–6 MB)
4. Trocar `PS4Font.cpp` pelo `src/text/Font.cpp` real (FreeType; sem HarfBuzz se necessário). (2–4 h; risco: texto quebrado até isto)
5. Criar `PS4Window` em modo Cairo: abrir SceVideoOut, alocar/registrar 2 buffers 1920×1080×4 em memória direta (copiar `ps4_native.cpp`). (2–3 h)
6. Criar `CairoImageSurface` ARGB32 1920×1080 (própria + `memcpy` por linha, ou `create_for_data` no backbuffer). (2 h; risco: layout B,G,R,A vs `0x80000000`)
7. Branch `#if ps4` em `NativeWindow.hx`: `context.type = CAIRO`, `context.cairo = cairo`, `context3D = null`. (2–4 h)
8. `ContextFlip()` = `cairo_surface_flush` + blit + `sceVideoOutSubmitFlip` + espera do flip event; `ContextMakeCurrent`/`Resize` viram no-op. (2–4 h)
9. Validar `RenderEvent` → `Stage.__render` no `CairoRenderer` e `HideSplashScreen`; exit segue via `sceSystemServiceLoadExec`. (1–2 h; risco: API Cairo BETA com lacunas)
10. Desligar sob Cairo: `FunkinFilterRenderer`, `ShaderFilter` de câmera, `FilterRenderer` do flixel-animate, filtros de `FunkinSprite`. (1–2 h)
11. Confirmar `FlxAnimate` (21 usos em `source/`) em BLITTING; se depender de GL, stub/fallback. (2–4 h; risco: personagens/stages com FlxAnimate)
12. Subir o FNF real até o menu e uma música; aceitar/documentar a perda dos shaders e filtros listados acima. (2–4 h)
13. Opcional: recriar BlueFade/ScreenWipe como gradientes Cairo (transições deixam de ser corte seco). (1–2 h)
14. Perf: medir FPS a 1920×1080; se baixo, cair para 1280×720/960×540 e deixar o VideoOut escalar. (2–4 h; risco grande de <30 fps no Jaguar)
15. Memória: ~16 MB de buffers diretos + superfície Cairo; confirmar orçamento direto (~768 MiB) com o heap hxcpp. (0,5 h)
16. Teste no console (dj): boot, gameplay e saída pelo Options → home sem CE-34878-0. (iterações)
17. Confirmar no klog `[lime-ps4] exit(0): sceSystemServiceLoadExec("exit")` na saída normal e em `ps4Fatal`. (0,5 h)
18. Se o Cairo performar: manter BLITTING e shaders desligados; efeitos podem voltar depois via CPU (`BitmapData`). (opcional)
19. Total estimado: 16–30 h + iterações no console; risco principal: performance e cobertura BETA do `CairoRenderer`. (—)
20. Alternativa descartada por ora: Piglet + blobs pré-compilados (captura offline com Shacc); exige console/ambiente com Shacc.

## Fase A implementada: Cairo/software → SceVideoOut

Implementação da Fase A do plano acima: o app não usa mais Piglet/EGL/GL.
O OpenFL/Flixel desenha em uma `CairoImageSurface` ARGB32 via
`CairoRenderer` (em modo `BLITTING`) e o `ContextFlip` copia o buffer para
os backbuffers 1920×1080 do `SceVideoOut`.

### O que mudou

- **Patch do Lime (`ps4/lime/lime-8.3.0.patch`, 8 arquivos):**
  - `LIME_CAIRO`/`LIME_PIXMAN`/`LIME_FREETYPE` ficam ligados também no
    `ps4`; `LIME_HARFBUZZ` continua desligado (`unless="ps4"`), e
    `PS4Font.cpp` (stub) só entra `unless="LIME_FREETYPE"`, então o
    `src/text/Font.cpp` real (FreeType) é compilado.
  - `project/lib/freetype-files.xml`: include e
    `-DFT_CONFIG_OPTION_USE_HARFBUZZ` condicionados a `LIME_HARFBUZZ`;
    zlib continua incondicional.
  - `LIME_OPENGL` com `unless="ps4"` desliga todo o bloco GL/glad no PS4
    (sem `-DLIME_OPENGL_GLES2`, sem `glad`/`OpenGLBindings.cpp`). O patch
    não mexe mais nesses dois arquivos.
  - `Window.h`: `virtual void SetCairoSurface(void *surface) {}`;
    `ExternalInterface.cpp`: prime `lime_window_set_cairo_surface`
    (`oov`); `NativeCFFI.hx`: declaração C++ e `CFFI.load` do prime.
  - `NativeWindow.hx`: ramo `#if ps4` cria
    `CairoImageSurface.new(ARGB32, width, height)` + `new Cairo(surface)`,
    chama `NativeCFFI.lime_window_set_cairo_surface(handle, surface)` e
    preenche `context.type = CAIRO`, `context.cairo` e
    `context.version = Cairo.versionString`; a criação de
    `NativeOpenGLRenderContext`/`GL` fica no `#else`.
  - `Build.xml`: mantém a seção `ps4` (PS4Application/Entropy/System/
    ThreadAtexit/Font condicional/Audio/ImageFormats), `-I` do include do
    Lime apontando para `${NATIVE_TOOLKIT_PATH}/../include` e
    `-I.../src`; `PS4System.cpp` aparece uma única vez.
- **`ps4/lime/PS4Application.cpp`:** backend reescrito sem Piglet, EGL ou
  GL:
  - mantém a ordem de módulos do sistema, `scePadInit` com prioridade
    700, `sceSystemServiceHideSplashScreen`, o interpose de `_exit` e a
    saída por `sceSystemServiceLoadExec("exit", nullptr)`;
  - `PS4Window` abre `SceVideoOut`, aloca dois buffers 1920×1080×4 em
    memória direta (2 MiB de alinhamento, `0x33` no mapeamento) e
    registra com `sceVideoOutSetBufferAttribute(..., 0x80000000, 1, 0,
    1920, 1080, 1920)`, como o `ps4_native.cpp`;
  - `ContextFlip()` faz `cairo_surface_flush`, amplia por vizinho mais
    próximo da superfície Cairo para o backbuffer ativo (com
    `dst = src | 0xFF000000` para forçar alpha opaco; B,G,R,A do Cairo
    ARGB32 casam com o formato `0x80000000`), submete
    `sceVideoOutSubmitFlip(..., ORBIS_VIDEO_OUT_FLIP_VSYNC, frameId)` e
    espera o flip via `sceVideoOutGetFlipStatus` + `sceKernelWaitEqueue`;
  - `ContextMakeCurrent` é no-op; `GetWidth`/`GetHeight` devolvem a
    resolução de render; `GetContext` devolve a superfície Cairo;
  - resolução de render: padrão 1280×720 (vinda do `project.xml`);
    `FUNKIN_PS4_RENDER=WxH` sobrescreve se `64..1920 × 64..1080`; valor
    inválido loga `[lime-ps4] invalid FUNKIN_PS4_RENDER=...` e mantém o
    padrão. A saída continua 1920×1080;
  - log a cada 2 s via `sceKernelDebugOutText`:
    `[lime-ps4] frame avg X.XX ms (render Y.YY ms), Z.Z fps over N frames`
    (tempo total do loop e trecho do `RenderEvent::Dispatch`, que inclui
    a espera do flip; fps calculado pelo tempo real decorrido).
- **Demo (`ps4/flixel`):**
  - `project.xml`: janela 1280×720, 60 fps, `<assets path="assets"
    embed="true" />`;
  - `assets/bfIcon.png` copiado de
    `assets/preload/images/charSelect/bfIcon.png` e embarcado no
    executável (sem I/O de arquivo em runtime);
  - `Main.hx`: `FlxGame(0, 0, GameState)` usa o tamanho da janela;
    `GameState` carrega o asset com
    `FlxG.assets.getBitmapData("assets/bfIcon.png")` e cai para
    `makeGraphic` se nulo; setas do controle (remapeadas no
    `pollPad`) movem o sprite; Options encerra;
  - `@:buildXml` inclui `lime`, `native-toolkit-cairo`,
    `native-toolkit-pixman`, `native-toolkit-freetype`, `zlib` e `lzma`
    (sem glad).
- **Toolchain/config:** `ps4-toolchain.xml` sem
  `-lScePigletv2VSH`/`-lScePrecompiledShaders`; `PS4Platform.hx` sem os
  haxedefs `LIME_OPENGL_GLES2`/`LIME_GLAD`; o workflow inclui
  `ps4/flixel/assets/**` nas duas chaves `hashFiles` do cache.

### Limitações conhecidas desta fase

- Flixel roda em `BLITTING` (`FlxG.initRenderMethod` escolhe BLITTING
  para contexto Cairo); `shader`/`filters` são ignorados pelo
  `CairoRenderer`: ficam de fora, por ora, `BlueFade`, `ScreenWipe`,
  blur/glow/outline/HSV/ColorSwap/máscaras/`InverseDots`,
  `RetroCameraFade`, filtros de CharSelect/CapsuleText e os `.frag` de
  scripts. Bitmap/vetor, alpha, matriz, blend modes do Cairo e
  `colorTransform` continuam.
- Sem áudio neste ciclo.
- FreeType está compilado e o `Font.cpp` real entra no lugar do stub,
  mas o demo ainda não desenha texto; HarfBuzz segue fora.
- Render em 1280×720 (ou `FUNKIN_PS4_RENDER`) ampliado por vizinho mais
  próximo para 1080p — bindings de shader/GL não existem mais no PS4.

### Verificação local (sem console)

- `clang++ --target=x86_64-pc-freebsd12-elf -fsyntax-only` (com
  `-DLIME_PS4 -DLIME_CAIRO -DLIME_FREETYPE -DSTATIC_LINK` e os includes
  dos submódulos) OK em `PS4Application.cpp`, `PS4System.cpp`,
  `PS4Audio.cpp`, `PS4ImageFormats.cpp`, `PS4Entropy.cpp`,
  `PS4ThreadAtexit.cpp`, `Font.cpp`, `CairoBindings.cpp` e
  `ExternalInterface.cpp`.
- Pré-compilação verificada dos 203 objetos de cairo/pixman/freetype com
  o alvo PS4 e o patch aplicado; patch do Lime validado com
  `git apply --check --reverse`.
- O Haxe/hxcpp completo e o empacotamento rodam no CI (`ps4-haxe`);
  ainda falta o teste no console.

### Próximo teste no console

1. Instalar o PKG do próximo build (CI) e abrir o app.
2. Conferir no klog: `[lime-ps4] render resolution 1280x720 (output
   1920x1080)`, `[lime-ps4] cairo surface 1280x720 stride 5120 ->
   output 1920x1080`, `[lime-ps4] video out ready: ...`, e a cada 2 s
   `[lime-ps4] frame avg ... ms (render ... ms), ... fps over ... frames`.
3. Na tela: fundo azul e o `bfIcon`; setas do controle movem o sprite;
   Options sai sem `CE-34878-0` (log `[lime-ps4] exit(0):
   sceSystemServiceLoadExec("exit")`).
4. Se o FPS estiver baixo, testar outra resolução de render (se o
   ambiente de launch permitir definir `FUNKIN_PS4_RENDER`, p.ex.
   `960x540`); o VideoOut continua em 1080p.

### Correção pós-CI: construtor de `CairoImageSurface`

O primeiro build da Fase A falhou no Haxe em
`NativeWindow.hx:143` (`Cannot call constructor like this`): o patch chamava
`CairoImageSurface.new(...)`, mas `CairoImageSurface` é um abstract com
construtor declarado (`public function new(format, width, height):CairoSurface`)
em `src/lime/graphics/cairo/CairoImageSurface.hx`; a chamada correta é
`new CairoImageSurface(CairoFormat.ARGB32, parent.__width, parent.__height)`.
Era o único uso de `.new(` no patch; `CairoImageSurface.create`/`fromImage`
não servem aqui porque o buffer precisa ser alocado pelo próprio Cairo.
`git apply --check --reverse` do patch continua OK.

## Fase B: endurecimento de crash (handlers de sinal, milestones, auditoria)

Objetivo: transformar qualquer falha nativa em uma linha legível no klog
(`[lime-ps4] ...`) com saída limpa via `sceSystemServiceLoadExec("exit")`, e
mapear o que ainda pode quebrar. Sem rebuild completo neste ciclo.

### O que mudou

- **`ps4/lime/PS4Application.cpp`:**
  - handlers para `SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGSYS`, `SIGABRT` e
    `SIGFPE`, instalados por construtor ELF (`constructor(101)`) — pega
    falhas em inicialização estática — e reafirmados em
    `CreateApplication()` com log do status (`[lime-ps4] crash handlers:
    altstack ok (0, errno 0), failed mask 0x00000000`); `sigaltstack` de
    64 KiB e `sigaction` com `SA_SIGINFO | SA_ONSTACK`; falha de
    `sigaction` é logada por sinal com errno.
    - O header do OpenOrbis define `sa_sigaction` como
      `__sa_handler.sa_sigaction`, mas o membro da union é
      `__sa_sigaction`; a atribuição usa `action.__sa_handler.__sa_sigaction`.
    - `sigaltstack`, `sigaction` e `sigemptyset` estão exportados em
      `libkernel.so`/`libkernel_sys.so` (conferido com `readelf -Ws`).
  - handler async-signal-safe (sem stdio, sem alocação; helpers próprios de
    hex/dec em buffer fixo de 1536 bytes, rodando na pilha de sinal): loga
    `[lime-ps4] SIGNAL <NOME> (<n>) code=... addr=0x... rip=0x... rsp=0x...`,
    duas linhas com os GP registers (`rax..r15`, `rbp`, `eflags`, `err`,
    `trap`, `cr2`), `[lime-ps4] SIGNAL last milestone: ...` e
    `[lime-ps4] SIGNAL exit: sceSystemServiceLoadExec("exit")`; escreve via
    `sceKernelDebugOutText`, chama `sceSystemServiceLoadExec("exit", nullptr)`
    e estaciona em `sceKernelUsleep`. Um segundo sinal durante o dump
    estaciona direto (não entra em loop).
  - milestones: `ps4Milestone()` guarda o texto em buffer duplo
    (`s_milestone[2][192]` + índice atômico release/acquire) para o handler
    nunca ler string pela metade, e loga `[lime-ps4] milestone: ...`.
    Pontos cobertos: `create application`, módulo interno
    SYSTEM_SERVICE, system modules, pad init (user/handle), `application
    created`, `make window`, resolução de render, memória direta mapeada,
    `VideoOut ready`, splash hidden, `window created`, `Cairo surface WxH
    stride S`, assets (abaixo), `first frame`, e heartbeat a cada 1 s no
    loop (`loop: frame N, render WxH, video H, buffer B`). O log de
    estatística de 2 s (`frame avg ...`) continua igual.
  - `createVideoOut()`: agora checa `< 0`/`!= 0` em
    `sceKernelCreateEqueue`, `sceVideoOutAddFlipEvent`,
    `sceKernelGetDirectMemorySize` (zero/insuficiente),
    `sceKernelAllocateDirectMemory`, `sceKernelMapDirectMemory` (rc e
    ponteiro) e `sceVideoOutRegisterBuffers`; qualquer falha loga
    `[lime-ps4] ... failed: 0x...` e `MakeWindow()` chama `ps4Fatal` →
    `sceSystemServiceLoadExec("exit")`. `sceVideoOutSetFlipRate`
    continuando a falhar só loga (`(continuing)`).
  - `ContextFlip()`: valida `s_video`, índice/buffer ativo, superfície não
    nula, `cairo_surface_status`, `data`/`width`/`height`/`stride`
    (`stride >= width*4`); `sceVideoOutSubmitFlip < 0` e
    `sceVideoOutGetFlipStatus < 0` logam e saem limpo
    (`ps4ExitCleanly(1)`). A espera do flip via `sceKernelWaitEqueue`
    deixou de ser `nullptr` (bloqueio infinito): timeout de 100 ms por
    espera, orçamento total de 5 s (`kFlipTimeoutUs`), erro de fila
    quebrada ou timeout logado no máximo 3 vezes; o loop segue e alterna o
    buffer.
  - `SetCairoSurface()`: valida status do Cairo, formato `ARGB32`,
    dimensões, `data` e `stride`; inconsistência loga
    `[lime-ps4] fatal: ...` e sai limpo em vez de pintar sobre superfície
    inválida.
  - `pollPad()`: `OrbisPadData` zerado antes de `scePadReadState`.
- **`ps4/lime/PS4ImageFormats.cpp`:** depois do `stbi_load_from_memory`,
  rejeita `w/h > 16384`, confere `imageBuffer->data`, `data->buffer`,
  `buffer->b != nullptr` e `buffer->length >= w*h*4` antes do `memcpy`.
  Antes, uma falha de `realloc` em `Bytes::Resize` (que seta `length` mesmo
  quando o ponteiro não muda) deixava `b` nulo e o `memcpy` estourava.
- **`ps4/lime/lime-8.3.0.patch` (ExternalInterface.cpp):**
  `lime_image_load_bytes` e `lime_image_load_file` chamam `PS4Milestone`
  (ponte `extern` em `namespace lime`, definida no `PS4Application.cpp`)
  via `ps4AssetMilestone`/`ps4AssetMilestoneFailed`: cada decode vira
  `assets: PNG <path> WxH` (ou `(memory)` para assets embarcados) e falha
  vira `assets: decode failed <path>`. Em alvos não-PS4 as funções são
  no-op. É o milestone de "assets" do boot (o carregamento do
  `bfIcon.png` acontece no Haxe, dentro do `FlxGame`).
- **`ps4/haxe/native/ps4_native.cpp` (demo nativo legado):** checa
  `sceVideoOutAddFlipEvent`, `sceKernelGetDirectMemorySize`,
  `sceKernelMapDirectMemory` (rc e ponteiro), `sceVideoOutSetFlipRate`
  (loga e segue), `sceUserServiceInitialize`/`GetInitialUser`/`userId >= 0`;
  `ps4_clear`/`ps4_draw_rect` checam `g_frameBuffers[g_active]` (e
  `w/h <= 0`); `ps4_present` checa `SubmitFlip < 0` e `GetFlipStatus < 0`,
  zera `status`/`evt`, espera no máximo 32 × 16 ms; `ps4_pad_update` zera
  `OrbisPadData`; `ps4_shutdown` desregistra buffers e apaga o equeue.
- **`NativeWindow.hx` (auditado, sem mudança):** `new
  CairoImageSurface(ARGB32, parent.__width, parent.__height)` vem de
  `cairo_image_surface_create`; em falha o Cairo devolve a superfície de
  erro estática (`cairo_surface_status != SUCCESS`), nunca NULL, então
  `new Cairo(surface)` é seguro e quem barra é `SetCairoSurface()`, que
  loga o status e sai limpo antes do primeiro flip. As dimensões já chegam
  clampadas por `MakeWindow()` (`>= 64`).

### Stubs restantes que podem causar crash (por risco)

1. **`PS4ImageFormats.cpp` — JPEG/BMP/SVG retornam `false`** (só PNG
   decodifica, stb com `STBI_ONLY_PNG`). `getBitmapData` devolve `null`
   para esses assets; o demo trata `null`, mas o Flixel/FNF pode não
   tratar (ex.: `FlxSprite.loadGraphic(null)` ou caminho de asset faltando
   no meio de um estado). Manter assets em PNG ou habilitar os decoders do
   stb.
2. **`PS4Audio.cpp` — todos os decoders (`Open`) retornam `false`**
   (Ogg/Opus/Flac/MP3/Wav). `AudioSource`/`Sound` não abrem; `lime_audio_decoder_info`/
   `lime_audio_decoder_decode` desreferenciam o ponteiro do decoder se o
   Haxe chamar com handle nulo (ex.: `AudioBuffer`/`Sound` que não cheque
   `null`). Sem OpenAL no build, o FNF V-Slice que assume stream aberto
   precisa de guarda ou de um decoder real.
3. **`PS4System.cpp` — `Gamepad`/`Joystick`/`FileDialog`/`System` stubs:**
   callbacks de `FileDialog` são chamados com `(nullptr, 0, -1)` — se o
   consumidor Haxe indexar `names` sem checar, quebra (o diálogo nunca
   abre); `Gamepad::GetDeviceGUID`/`Joystick::GetDeviceGUID` devolvem
   `nullptr` (os wrappers do Lime checam); `System::GetDirectory` devolve
   `/app0/` e `/data/funkin/` fixos — se o sandbox real não for `/app0`,
   `fopen` falha e vira `assets: decode failed` (sem crash). `File::Read`
   em modo Bytes usa `s->bytes->b` sem checar `b` nulo; hoje só é usado
   com Bytes válido (`Resource(&bytes)`), mas um `Bytes` com `length > 0`
   e `b == nullptr` (Resize falho) estouraria o `memcpy`.
4. **`PS4Font.cpp` — não é compilado hoje:** `Build.xml` mantém
   `LIME_FREETYPE=1`, então o `src/text/Font.cpp` real (FreeType) entra
   no lugar (`PS4Font.cpp` é `unless="LIME_FREETYPE"`). Se alguém desligar
   FreeType, os stubs devolvem `nullptr` em `GetFamilyName`,
   `GetGlyphIndices` e `GetGlyphMetrics` e 0 em `GetHeight`; texto pode
   quebrar quem espera ponteiro não nulo.
5. **`PS4Application.cpp` — lacunas sem crash direto:** `ReadPixels`,
   `SetIcon` e `SetCursor` são no-op; `Resize` é ignorado (loga); `Alert`
   devolve 0; `GetDisplayMode` fixa 60 Hz; `SetFrameRate` só muda o passo
   do loop. `screen`/`readPixels` do Flixel voltam vazios — não derruba,
   mas capturas de tela saem em branco.
6. **`ps4_native.cpp` (demo legado, fora do build do Flixel):**
   `localtime_r`/`gmtime_r` usam `localtime`/`gmtime` não reentrantes
   (risco só com duas threads chamando junto); `ps4_sleep_ms` não limita
   `ms` negativo (cast para `unsigned` gigante no `sceKernelUsleep`).

### Verificação local (sem console)

- `clang++ --target=x86_64-pc-freebsd12-elf -fsyntax-only` (flags do
  build PS4: `-DLIME_PS4 -DLIME_CAIRO -DLIME_FREETYPE -DSTATIC_LINK
  -D_GNU_SOURCE`) OK em `PS4Application.cpp`, `PS4ImageFormats.cpp`,
  `ExternalInterface.cpp` e `ps4_native.cpp`.
- `git apply --check --reverse` do `ps4/lime/lime-8.3.0.patch` OK (8
  arquivos; `ExternalInterface.cpp` agora com os helpers de milestone de
  asset).
- O Haxe/hxcpp e o pacote rodam no CI (`ps4-haxe`); falta o teste no
  console.

### Próximo teste no console

1. Abrir o PKG do CI e conferir no klog a sequência de milestones:
   `crash handlers: altstack ok ...`, `milestone: create application`,
   `... VideoOut ready ...`, `... window created ...`, `milestone: Cairo
   surface ...`, `milestone: assets: PNG ...`, `milestone: first frame:
   ...`, e depois `milestone: loop: frame ...` a cada 1 s.
2. Se o app morrer, o klog agora deve ter `[lime-ps4] SIGNAL <NOME> ...`
   com `si_addr`, `rip`, registradores e `SIGNAL last milestone: ...`; o
   último milestone aponta o estágio exato (ex.: `assets: ...` antes do
   primeiro frame).

## Crash pós-"render resolution": PRX_NOT_RESOLVED_FUNCTION (libSceVideoOut)

O klog de 2026-12-21 22:31 (build `c0b57bb50`, antes de `1232e5bfa`)
mostra o app morrendo logo depois de
`[lime-ps4] render resolution 1280x720 (output 1920x1080)` com:

- `# exception: 0xa0020101 (PRX_NOT_RESOLVED_FUNCTION)`
- `=== Call to unpatched function is detected!!! ===`
  - `Module Path: /app0/eboot.bin`
  - `Caller Address: 0x0000000000f9bd10`
  - `Required Module Name: libSceVideoOut`
  - `Required Function NID: 0x529DFA3D393AF3B1`

### Causa

- No `out/Main` do artifact `50941669521` (run do `c0b57bb50`), o texto
  carrega em `0x400000`; `0xf9bd10 - 0x400000 = 0xb9bd10` é
  `sceVideoOutOpen@plt` (conferido com `llvm-objdump`), e o primeiro frame
  do backtrace (`0xca08b7 - 0x400000 = 0x8a08b7`) cai em
  `lime::MakeWindow`. Ou seja: a primeira função chamada depois do log é
  `sceVideoOutOpen`, a primeira do `createVideoOut()`.
- A lista `dynamic libraries` do klog não tem `libSceVideoOut.sprx`
  (nem `libSceNet.sprx`). O `DT_NEEDED` do ELF pede `libSceVideoOut.so`,
  mas o loader do sandbox não carrega o módulo sozinho; o stub da PLT fica
  "unpatched" e o primeiro call vira a exceção 0xa0020101.
- Auditoria dos imports: `llvm-readelf --dyn-syms` no `out/Main` dá 122
  símbolos `UND` no `c0b57bb50` (123 no `1232e5bfa`, que soma
  `sigaltstack`). Cruzando com as exportações dos stubs do toolchain
  (`/tmp/opencode/oo-libs/OpenOrbis/PS4Toolchain/lib/*.so`) e com os
  módulos carregados no klog (`libkernel`, `libkernel_sys`,
  `libSceLibcInternal`, `libSceSysmodule`, `libSceRandom`, `libSceIpmi`,
  `libSceRegMgr`, `libSceSystemService`, `libSceSysCore`, `libSceMbus`,
  `libSceUserService`, `libSceAudioOut`, `libScePad`), só 8 imports não
  têm exportador em módulo carregado:
  - `libSceVideoOut`: `sceVideoOutOpen`, `sceVideoOutAddFlipEvent`,
    `sceVideoOutSetBufferAttribute`, `sceVideoOutRegisterBuffers`,
    `sceVideoOutSetFlipRate`, `sceVideoOutSubmitFlip`,
    `sceVideoOutGetFlipStatus`;
  - `libSceNet`: `sceNetGetDnsInfo`.
  Todo o resto resolve em `libkernel.so`/`libkernel_sys.so` ou nos módulos
  carregados; nada importa de `libSceFios2`, `libSceRtc` ou
  `libSceShellCoreUtil`.

### Correção (`ps4/lime/PS4Application.cpp`)

- Novo helper `loadInternalSysmodule()` chamando
  `sceSysmoduleLoadModuleInternal`, com log
  `[lime-ps4] internal <NOME> module: 0x...` e milestone. Em
  `CreateApplication()`, logo depois de `SYSTEM_SERVICE`, carrega:
  - `ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT` (`0x80000022`);
  - `ORBIS_SYSMODULE_INTERNAL_NET` (`0x8000001C`).
- Se o load interno falhar (`< 0`), `loadSystemModules()` tenta o fallback
  por path: `<sandbox>/common/lib/libSceVideoOut.sprx` e
  `libSceNet.sprx`, pelo mesmo `loadModule()` que já carrega
  `libScePad`/`libSceUserService` etc.
- `createVideoOut()` agora grava milestone imediatamente antes de cada
  chamada (`VideoOut: calling sceVideoOutOpen`,
  `... sceKernelCreateEqueue`, `... sceVideoOutAddFlipEvent`,
  `... sceKernelGetDirectMemorySize`, `... sceKernelAllocateDirectMemory`,
  `... sceKernelMapDirectMemory`, `... sceVideoOutSetBufferAttribute`,
  `... sceVideoOutRegisterBuffers`, `... sceVideoOutSetFlipRate`) e depois
  do retorno. Assim o próximo klog aponta a função exata, mesmo que a
  exceção não passe pelo handler de sinais.
- O handler de crash já instalado em `1232e5bfa` continua imprimindo
  `[lime-ps4] SIGNAL last milestone: <texto>`; o klog acima é do build
  anterior (por isso só mostra `render resolution` sem o prefixo
  `milestone:`). No próximo build, cada milestone também é emitido ao vivo
  (`[lime-ps4] milestone: ...`).

### Verificação local

- `clang++ --target=x86_64-pc-freebsd12-elf -fsyntax-only` com as flags do
  build PS4: OK em `PS4Application.cpp` (sem warnings novos).
- `llvm-objdump`/`llvm-readelf` no artifact `50947437569` e no artifact
  `50941669521`: imports e endereços conferidos.
- Sem alteração no patch do Lime; falta o teste no console com o PKG novo.

## Crash SIGPIPE depois da Cairo surface (escrita em stderr)

O klog do build `7dd752f7a` passa por
`[lime-ps4] milestone: Cairo surface 1280x720 stride 5120 -> output 1920x1080`
e cai logo em seguida em `SIGPIPE` (sinal 13), com `rip=0x80000348c`
(stub de `write` em `libkernel_sys`), `rdi=2` (fd 2, `stderr`), `rsi` no
stack e `r14=0x20`.

### Causa

- No sandbox do PS4 ninguém lê fd 1/2. Qualquer `write()` em `stdout` ou
  `stderr` vira `EPIPE` e o kernel levanta `SIGPIPE`, cuja ação padrão
  mata o processo.
- O `ps4Log()` escrevia a mesma linha em `sceKernelDebugOutText` **e** em
  `stderr` (`fputs`/`fflush(stderr)`); o `ps4Fatal()` fazia o mesmo, e os
  caminhos de saída ainda chamavam `fflush(nullptr)`, que descarrega todos
  os streams.
- O `trace()` do Haxe também termina em `printf` + `fflush(stdout)`:
  `__trace`/`__hxcpp_print_string` usam `PRINTF`, definido como `printf`
  em `hx/StdLibs.cpp` (o define de Android só vale com `HX_ANDROID`), e
  caminhos de erro do hxcpp chamam `fprintf(stderr, ...)` (`CFFI.cpp`,
  `Lib.cpp`).

### Correção (`ps4/lime/PS4Application.cpp`)

- `ps4Log()` e `ps4Fatal()` agora escrevem só em
  `sceKernelDebugOutText(0, ...)`; `fputs(stderr)`, `fflush(stderr)` e
  `fflush(nullptr)` foram removidos dos caminhos de log e de saída.
- `SIGPIPE` é ignorado no mesmo constructor (101) que instala os handlers
  (`sigaction(SIGPIPE, SIG_IGN)`), antes de qualquer escrita. O status
  aparece como `[lime-ps4] SIGPIPE ignored: ok (0, errno 0)` quando o
  `CreateApplication()` reimprime o estado. Qualquer `write()` perdido em
  fd 1/2 vira `EPIPE` e o app continua.
- As funções públicas de stdio são definidas no fim do arquivo
  (`printf`, `vprintf`, `fprintf`, `vfprintf`, `fputs`, `puts`, `fputc`,
  `putchar`, `fwrite`, `perror`) e mandam tudo para
  `sceKernelDebugOutText`. A `libc.a` do OpenOrbis guarda uma função por
  objeto (`printf.lo`, `fputs.lo`, ...), então o linker não puxa mais os
  objetos da libc: as chamadas do hxcpp caem nessas definições.
  `snprintf`/`vsnprintf` continuam da libc (usados pelo próprio log).
- Handler de sinal ganhou varredura de stack: imprime os primeiros 24
  qwords a partir de `rsp`, um por linha
  (`[lime-ps4] SIGNAL stack rsp+0x00: 0x...`), marcando com `<eboot>`
  os valores dentro de `0x400000..0x161c000` para colar direto no
  `llvm-symbolizer`. `rsp` fora de `0x10000..0x800000000000` imprime
  zeros em vez de ler memória inválida.
- Milestones novos em volta do primeiro `RenderEvent::Dispatch` no
  `Update()`: `first frame start: Stage render` e
  `first frame end: Stage render` (resetados quando uma surface nova é
  registrada). O milestone do `ContextFlip` passou a se chamar
  `first present: Cairo surface ...`.

### Verificação local (sem console)

- `clang++ --target=x86_64-pc-freebsd12-elf -fsyntax-only -Wall -Wextra`
  com as flags do build PS4: OK em `PS4Application.cpp`, sem warnings.
- Sem mudança no patch do Lime: o workflow copia
  `ps4/lime/PS4Application.cpp` por cima do checkout já patchado.
- Falta o teste no console: o próximo klog deve mostrar
  `SIGPIPE ignored: ok`, `milestone: first frame start: Stage render`,
  `milestone: first frame end: Stage render`, `milestone: first present:
  Cairo surface ...` e depois `milestone: loop: frame ...`.

## Correção de link do build `4932957e1`: `--wrap` no lugar de redefinir a libc

O build do run `51019668559` falhou no link com:

- `ld.lld: error: duplicate symbol: fwrite`
- definido em `PS4Application.cpp` e em `libc.a(fwrite.lo: fwrite_unlocked)`

A seção anterior definia os nomes públicos de stdio direto no executável;
isso não linka porque os membros da `libc.a` exportam aliases extras junto
com a função pedida.

### Passo 1: membros da `libc.a` para cada função redefinida

`llvm-nm --defined-only -g` em cada `.lo` extraído de
`libc.a` (`OO_PS4_TOOLCHAIN/lib/libc.a`):

| função | `.lo` | outros símbolos exportados pelo `.lo` |
|---|---|---|
| `printf` | `printf.lo` | — |
| `vprintf` | `vprintf.lo` | — |
| `fprintf` | `fprintf.lo` | — |
| `vfprintf` | `vfprintf.lo` | — |
| `fputs` | `fputs.lo` | `fputs_unlocked` (W) |
| `puts` | `puts.lo` | — |
| `fputc` | `fputc.lo` | — |
| `putchar` | `putchar.lo` | — |
| `fwrite` | `fwrite.lo` | `__fwritex` (T), `fwrite_unlocked` (W) |
| `perror` | `perror.lo` | — |

`fwrite.lo` é puxado por referências internas a `__fwritex` (3 em
`libc.a`) e/ou `fwrite_unlocked`; como o mesmo membro também define
`fwrite`, a definição forte em `PS4Application.cpp` colidiu. `fputs.lo`
tem o mesmo formato com `fputs_unlocked`.

### Correção

- `ps4/haxe/toolchain/ps4-toolchain.xml`: flags `--wrap=printf`,
  `--wrap=vprintf`, `--wrap=fprintf`, `--wrap=vfprintf`, `--wrap=fputs`,
  `--wrap=puts`, `--wrap=fputc`, `--wrap=putchar`, `--wrap=fwrite`,
  `--wrap=perror` no `linker id="exe"`.
- `ps4/lime/PS4Application.cpp`: as definições viraram
  `__wrap_printf`, `__wrap_vprintf`, `__wrap_fprintf`, `__wrap_vfprintf`,
  `__wrap_fputs`, `__wrap_puts`, `__wrap_fputc`, `__wrap_putchar`,
  `__wrap_fwrite` e `__wrap_perror`. O executável não define mais nenhum
  nome da libc (fora `_exit`, que já era a interposição intencional do
  stub de `libkernel_sys`).
- Só `stdout` e `stderr` são redirecionados para `sceKernelDebugOutText`.
  Para qualquer outro `FILE*`, os wrappers chamam o símbolo real da libc
  via `__real_vfprintf`, `__real_fputs`, `__real_fputc` e `__real_fwrite`
  (o linker converte `__real_X` em `X`). Isso preserva arquivos de
  verdade: `PS4System.cpp` implementa `File::Write` com `fwrite`.
- Cuidado com `vsnprintf`: na musl ele é implementado chamando `vfprintf`
  num `FILE*` falso na stack (callbacks `sn_write`). Se `vfprintf` fosse
  redirecionado sem checar o stream, `ps4DebugV` → `vsnprintf` →
  `__wrap_vfprintf` → `ps4DebugV` entraria em recursão infinita. A checagem
  `stream == stdout || stream == stderr` deixa o `FILE*` falso passar por
  `__real_vfprintf`.

### Verificação local (sem console)

- Compilado `PS4Application.cpp` a objeto com as flags PS4
  (`clang++ --target=x86_64-pc-freebsd12-elf -c -Wall -Wextra`): sem
  warnings; definidos apenas os 10 `__wrap_*` (mais os símbolos C++ de
  `lime::`); indefinidos `__real_fputc`, `__real_fputs`, `__real_fwrite`,
  `__real_vfprintf`, `snprintf`, `vsnprintf`, `stdout`, `stderr`.
- Interseção dos símbolos definidos em `PS4Application.o` com
  `libc.a`, `libc++.a`, `libc++abi.a`, `libkernel.so`, `libkernel_sys.so`
  e `libSce*.so`: só `_exit` (de `libkernel.so`/`libkernel_sys.so`,
  interposição esperada) e `GCC_except_table10` (símbolo local, não
  global). Nenhum `__wrap_*` existe nas bibliotecas do toolchain.
- Link de teste local com `ld.lld` + `link.x` + `crt1.o` + `libc.a` +
  `libc++.a` + todas as `--wrap`: link OK (o mesmo programa que chamava
  `printf`/`fprintf`/`fwrite`/`perror` antes colidiria). No ELF gerado:
  `fwrite`, `fwrite_unlocked`, `__fwritex`, `fputs`, `fputs_unlocked`,
  `printf` e `vfprintf` continuam vindo da `libc.a` sem duplicata; as
  chamadas de `main` caem em `__wrap_*`; o call interno de `vsnprintf`
  cai em `__wrap_vfprintf`, que compara com `stdout`/`stderr` e salta
  para o `vfprintf` real no caminho não-console.
- No console: próximo teste é instalar o PKG do próximo CI e conferir
  que o app passa da `Cairo surface` e imprime `SIGPIPE ignored: ok`,
  `first frame start/end` e `first present`.

## Crash `Command not found : f` e saída limpa (2026-12-22)

### Causa raiz

O `klog-app.txt` da última execução mostra a sequência:

```
[lime-ps4] milestone: Cairo surface 1280x720 stride 5120 -> output 1920x1080
Command not found : f
[lime-ps4] exit(1): sceSystemServiceLoadExec("exit")
```

`Command not found : %S` vem de `Process.cpp:314` do hxcpp
(`hx/libs/std/Process.cpp`, `_hx_std_process_run`), não do código do Lime:

1. `FlxSplash.create()` cria o primeiro `TextField`; o OpenFL chama
   `TextEngine.getDefaultFont()`.
2. Como o target PS4 também define `linux` (exigido pelo hxcpp), o OpenFL
   entra no branch `#elseif linux` de `openfl/text/_internal/TextEngine.hx`
   (linhas 438–456) e executa `new Process("fc-match", ["sans", "-f%{file}"])`
   para `_sans`, `_serif` e `_typewriter`.
3. No PS4 o `fork` da libc (`fork.lo` → `rfork` → `rfork_thread`) retorna 0
   como se fosse o processo filho. O `Process.cpp` entra no branch filho,
   `execvp("fc-match")` falha (não existe fontconfig no sandbox) e ele
   imprime `Command not found : f` e chama `exit(1)`.
4. O `%S` (wide string) imprime só `f` porque a libc do PS4 é C com
   `wchar_t` de 2 bytes, enquanto o C++ do hxcpp é compilado com o
   `wchar_t` builtin de 4 bytes do clang: o `cmd.wchar_str()` é lido com o
   passo errado e para no primeiro byte nulo.
5. O `exit(1)` cai em `_exit` → `sceSystemServiceLoadExec("exit")`. O shell
   até descarrega o app (`Kill for LoadExec(0x47)`, `NOTE_EXIT`), mas depois
   tenta iniciar `"exit"` como se fosse um ELF e registra
   `[AppMgr] Exit spawn failed : 0x80aa001a ELF path=exit`. O `0x80aa001a`
   é erro de spawn do shell, não retorno para o nosso processo.

### Correções

- **`main` e `argv`** (`ps4/haxe/toolchain/ps4-toolchain.xml` +
  `ps4/lime/PS4Application.cpp`):
  - flag `--wrap=main` no linker;
  - `__wrap_main` registra no klog o `argc`, o ponteiro `argv` e os
    primeiros até 8 argumentos recebidos do crt (`main: received argc=...
    argv=... argv[0]="..."`), grava o milestone
    `main: crt argc=... argv[0]="..." -> forced argc=1` e chama
    `__real_main(1, {"eboot.bin", NULL})`;
  - o `main` gerado pelo hxcpp guarda `_hxcpp_argc=1` e
    `_hxcpp_argv={"eboot.bin", NULL}`; `Sys.args()` itera
    `for(i = 1; i < argc; i++)`, então retorna lista vazia;
  - validado localmente com `ld.lld` + `crt1.o` do toolchain:
    `_start_ps4_c` passa `__wrap_main` para `__libc_start_main` e o símbolo
    `main` real continua no ELF para `__real_main`.
- **`fork` e `fc-match`**:
  - flag `--wrap=fork`; `__wrap_fork` devolve `-1` com `errno=ENOSYS` e loga
    uma vez `fork() refused on PS4 (errno ENOSYS)`. O branch filho do
    `Process.cpp` não roda mais; chamadas a `new Process` retornam handle
    nulo (e `Process.hx` do Haxe lança `Eof`/erro em vez de `exit(1)`).
  - `ps4/openfl/patch_textengine.py`, rodado pelo workflow depois de
    `hmm install` em `$RUNNER_TEMP/ps4-deps/.haxelib`: insere `#if ps4` no
    branch `#elseif linux` do `TextEngine.hx` registrando os defaults via
    `findFont("Noto Sans Regular")`, `findFont("Noto Serif Regular")` e
    `findFont("Noto Mono")` (mesmo caminho do branch `#else`). Com
    `PS4Font.cpp` stubado, `lime_font_load_file()` retorna nulo sem abrir
    arquivo nem criar processo; `findFont`, `DefaultFontSet`,
    `getFontInstance` e `getFormatHeight` toleram `Font` nulo. O script é
    idempotente, procura o `TextEngine.hx` recursivamente e falha com erro
    se o bloco âncora não existir.
- **`sigaltstack` errno 22** (`ps4/lime/PS4Application.cpp`):
  - o kernel PS4 (FreeBSD) lê `stack_t` como `{ss_sp, ss_size, ss_flags}`,
    mas o header musl do OpenOrbis declara `{ss_sp, ss_flags, ss_size}`;
    o kernel lia `size` no offset 8 (que era `ss_flags=0`) e retornava
    `EINVAL`;
  - agora tenta primeiro o layout do header; se falhar, tenta o layout
    FreeBSD `{void *ss_sp; size_t ss_size; int ss_flags;}`; se ambos
    falharem, instala os handlers sem `SA_ONSTACK`;
  - log: `altstack: ok via freebsd layout (rc 0, errno 0; abi layout errno
    22)` e `crash handlers: SA_ONSTACK on, failed mask 0x00000000` (ou
    `off` se caiu no fallback).
- **saída limpa**:
  - `ps4RequestAppExit()` obtém `sceSystemServiceGetAppIdOfBigApp()` (com
    fallback para `sceSystemServiceGetAppIdOfMiniApp()`) e chama
    `sceSystemServiceKillApp(appId, -1, 0, 0)`; só usa
    `sceSystemServiceLoadExec("exit", NULL)` se não houver appId ou se o
    `KillApp` retornar negativo;
  - `ps4ExitCleanly` e o handler de sinal passam pelo mesmo helper; o log
    mostra `exit(0): sceSystemServiceKillApp(appId=0x..., how=-1) -> 0x...`
    e, se houver fallback, `fallback sceSystemServiceLoadExec("exit") -> ...`;
  - depois parqueia em `sceKernelUsleep`, sem retornar para o stub `_exit`.

### Verificação local (sem console)

- `PS4Application.cpp` compila sem warnings/erros com as flags PS4.
- `llvm-nm` no objeto: `__wrap_main`, `__wrap_fork` e `_exit` definidos;
  `__real_main`, `sceSystemServiceKillApp`, `sceSystemServiceGetAppIdOfBigApp`,
  `sceSystemServiceGetAppIdOfMiniApp` e `sceSystemServiceLoadExec`
  indefinidos.
- `libSceSystemService.so` exporta `sceSystemServiceKillApp` (`0x219a`),
  `GetAppIdOfBigApp` (`0x20c8`), `GetAppIdOfMiniApp` (`0x20d2`) e `LoadExec`
  (`0x21e0`).
- `patch_textengine.py` testado sobre uma cópia do
  `openfl/text/_internal/TextEngine.hx`: patch aplicado uma vez e segunda
  execução reporta `already patched`.
- Link de teste com `ld.lld`, `link.x`, `crt1.o` e `--wrap=main`: o
  `_start_ps4_c` chama `__wrap_main` e o `main` do hxcpp permanece no ELF.

### Próximo teste no console

1. Baixar o PKG do próximo CI e instalar.
2. Conferir no klog:
   - `[lime-ps4] main: received argc=... argv=... argv[0]="..."`
   - `[lime-ps4] milestone: main: crt argc=... argv[0]="..." -> forced argc=1`
   - `[lime-ps4] altstack: ok via ... layout` e `SA_ONSTACK on`
   - `[lime-ps4] fork() refused on PS4 (errno ENOSYS)` (só se algo tentar
     criar processo; o esperado é nem aparecer, por causa do patch do
     `TextEngine`)
   - ausência de `Command not found : f`
   - `first frame start/end` e `first present`
3. Sair pelo Options (ou provocar erro) e confirmar no klog
   `exit(0): sceSystemServiceKillApp(appId=0x..., how=-1) -> 0x0` (ou pelo
   menos outro retorno, sem `[AppMgr] Exit spawn failed ... ELF path=exit`),
   com o shell voltando à UI sem `CE-34878-0`.

## Build `-debug` e ELF com DWARF no `ps4-haxe.yml` (2026-12-26)

- `.github/workflows/ps4-haxe.yml`:
  - `haxelib run lime build ps4 -debug -verbose -nocffi` (ativa `-debug` no
    Haxe/hxcpp e `-g` no `ps4-toolchain.xml`, gerando `ApplicationMain-debug`
    com DWARF e stack traces Haxe);
  - `LIME_ELF` aponta para `ps4/flixel/build/ps4/obj/ApplicationMain-debug` e o
    passo de empacotamento valida `.debug_info` em `ps4/haxe/out/Main` via
    `readelf -S`, mantendo o ELF com símbolos no artifact `ps4-haxe`.
- Renderizador Cairo inalterado; aguardando o `klog` do run `51962115251`
  (`a7a6e537f`) ou deste build `-debug`.

## `Null Object Reference` em `Assets.getBitmapData()` sob Cairo (2026-12-26)

- O `klog` do console mostrou todo o boot funcionando até o `GameState`:
  - `SceVideoOut` abriu em `1920x1080` com superfície Cairo `1280x720`;
  - `__wrap_main`, `altstack` (layout FreeBSD), `SA_ONSTACK`, decodificação de
    PNG em memória (`PS4ImageFormats`), `Preloader` e `Main::new` rodaram sem
    crash;
  - `haxe: preStateCreate GameState` foi registrado e `GameState::create`
    (`ps4/flixel/src/Main.hx:94`) chamou
    `FlxG.assets.getBitmapData("assets/bfIcon.png")`;
  - em `openfl/utils/Assets.hx:143` (fork `FunkinCrew/openfl`), a checagem de
    textura ASTC fazia `openfl.Lib.current.stage.context3D.isASTCSupported()`
    sem verificar se `stage.context3D` é nulo. Sob renderização por software
    (Cairo), `context3D` é `null`, lançando `Error : Null Object Reference`;
  - na saída, `KillApp` encerrou o processo sem `CE-34878-0`.
- Correção:
  - criado `ps4/openfl/patch_assets.py`, que adiciona guarda de nulidade em
    `openfl.Lib.current`, `.stage` e `.stage.context3D` antes de chamar
    `isASTCSupported()`, permitindo cair no caminho `LimeAssets.getImage()`;
  - integrado ao step **Patch OpenFL for PS4** em
    `.github/workflows/ps4-haxe.yml` e validado localmente contra o
    `Assets.hx` do commit fixado (`74a51908`).
