# Estudo: rodar `.ipa`/`.app` iOS nativamente no Android

Data: 2026-12-06. Origem: três estudos paralelos (projetos existentes, ABI Darwin×Android, reaproveitamento do
ios-browser-lab) mais o MVP deste repositório. O que foi **medido aqui** está marcado como _verificado_; o resto é
pesquisa de subagente (afirmação, não fato) e deve ser reconferido antes de virar decisão.

## A ideia central

O ios-browser-lab precisa de um motor AArch64 (interpretador + tradutor arm64→wasm) porque o navegador não executa
arm64. **Um celular Android já é arm64.** O código de máquina de um app iOS (build de desenvolvimento, arm64, não
criptografado) pode rodar direto na CPU. O que muda não é o processador: é o sistema embaixo (dyld, libSystem,
kernel, frameworks). O "motor" vira um **loader Mach-O nativo + userland com ABI Darwin sobre a bionic**.

| no navegador (ios-browser-lab) | no Android (este projeto) |
|---|---|
| interpretador/JIT arm64→wasm | **CPU real**, velocidade nativa (_verificado_: laço de 2·10⁷ divisões em ~0,1 s) |
| loader Mach-O em JS (`macho/*.js`) | loader em C (`native/loader.c`); a lógica do JS porta 1:1 |
| libSystem como funções JS | libSystem em C sobre a bionic (`native/libsystem.c`) |
| memória virtual em ArrayBuffer | `mmap` anônimo RW → `mprotect` RX (_verificado_ em `untrusted_app`, targetSdk 35) |
| dylibs abertas (objc4, CF, Foundation, Swift, OpenSwiftUI…) | **as mesmas dylibs Mach-O já construídas**, carregadas pelo loader nativo (libobjc, libc++abi, libunwind, libsystem_blocks: feito) |
| Canvas 2D pinta a display list "WCB1" | Canvas/Skia/`ANativeWindow` pinta a mesma display list |

## O que já existe (dez/2026)

- **touchHLE** (MPL-2.0, ativo): só apps 32-bit de iPhone OS 2–4, CPU emulada (dynarmic), UIKit/GLES em HLE.
  Prova que HLE de framework funciona, mas não serve para arm64 nativo.
- **Cider/Cycada** (Columbia, 2014): executava iOS no Android com **kernel modificado** (personas, código XNU dentro
  do Linux). Inviável sem root; o conceito de "função diplomata" (thunk de ABI na fronteira com GLES/áudio) continua útil.
- **Darling** (GPL-3.0): macOS no Linux; melhor referência de libSystem/Mach em userland (darlingserver). x86-first, GPL
  (não pode ser linkado aqui, só estudado).
- **ipasim** (morto), **WinObjC** (MIT, arquivado): UIKit sobre Windows; referência.
- **Emulação de sistema** (xnu-qemu, QEMUAppleSilicon, Corellium): sem execução nativa nem velocidade útil no telefone.
- **Onda de 2026, todos experimentais** (segundo o subagente; não reverificado):
  - **ioswine**: usa o shared cache **da Apple** extraído de IPSW, exige root + SELinux permissive + PAC. Viola as regras deste projeto.
  - **ib-2-3-android** (MIT) e o fork **Kreijstal/ios-android-runtime** (MIT): runtime reimplementado, Swift + fatia de
    OpenSwiftUI; o fork "ainda não verificado no Android".
  - **iosrt/iosports**, **xnuroid**: loaders com chained fixups e thunks variádicos, focados em jogos (GLES/Unity).
  - **APKs "iOS emulator" das lojas**: golpe ou launcher; não executam `.ipa`.
- **Lacuna que ninguém preencheu**: userland **aberto** (objc4 + CoreFoundation + Swift + OpenSwiftUI) com execução
  nativa num Android **sem root**. É exatamente o que o ios-browser-lab já tem construído.

## Obstáculos técnicos e mitigação

| # | problema | mitigação | estado |
|---|---|---|---|
| 1 | Variádicos: Darwin põe todos na pilha (slots de 8 B), AAPCS64 em registradores | trampolim asm `mov xN, sp; b impl` + `va_list` da bionic com `__stack=sp`, offsets 0 → `vfprintf` da própria bionic lê os slots Darwin | _verificado_ (printf com int/long/double/long double/char/str, sscanf) |
| 2 | `long double` Darwin = double | reescrever `%Lf`→`%f`, `*l` → versões double | _verificado_ (`%.2Lf`) |
| 3 | constantes/structs diferentes (`O_*`, `struct stat`, `dirent`, relógios, errno) | tradução por shim | _verificado_ (open O_CREAT, stat, clock_gettime); errno traduzido para a numeração Darwin na leitura (`___error`), com os textos do Darwin (s71) |
| 4 | `pthread_mutex_t` etc. com assinatura Darwin (`PTHREAD_MUTEX_INITIALIZER` estático) | objeto bionic alocado à parte, ponteiro guardado no objeto Darwin, init preguiçoso | _verificado_ (4 threads, mutex + cond) |
| 5 | TLS `__thread` (`__thread_vars`, `tlv_get_addr`) | thunk asm que preserva todos os registradores + `pthread_key` por imagem | _verificado_ |
| 6 | TSD via `mrs tpidrro_el0` (Darwin) — no Linux vale 0 e o usuário não pode escrever | nas imagens **do runtime** (sysroot), cada `mrs` vira `b ilha`; a ilha chama `dsh_tsd_common`, que preserva todos os registradores e flags e devolve o bloco TSD Darwin da thread (768 slots: [0] pthread_self, [3] porta mach, chaves 0x100–0x1ff). No código **do app**: só contado e relatado, nunca patchado | _verificado_ (169 sítios da libobjc; objc-threads com 8 threads) |
| 7 | `svc #0x80` cru no app executaria a syscall Linux de x8 | varrer `svc` no `__text` e recusar por nome / seccomp | pendente |
| 8 | x18: Darwin reserva, Android usa para ShadowCallStack | ninguém escreve x18; runtime compilado com `-fno-sanitize=shadow-call-stack` | ok por construção |
| 9 | heap tagging (Scudo põe tag no byte alto) × tagged pointers do objc4 | o guest não usa a heap da bionic: `malloc` & cia. vêm do heap guest (`guestheap.c`); manifesto com `allowNativeHeapPointerTagging=false`, CLI com `mallopt` | _verificado_ |
| 10 | ISA não-ponteiro do objc4: classes e blocos abaixo de `OBJC_VM_MAX_ADDRESS` (0xFC0000000) | imagens em 0x1_0000_0000–0x3_0000_0000 e heap guest em 0x3_0000_0000–0xF_0000_0000, reservados com `MAP_FIXED_NOREPLACE` (a imagem principal cai no endereço preferido) | _verificado_ |
| 11 | arm64e / PAC | recusado por nome (debug builds são arm64) | _verificado_ (recusa) |
| 12 | crash do guest não pode derrubar o app | handler de sinal por thread guest + `siglongjmp`, `sigaltstack`; depois: processo `:guest` separado | _verificado_ (SIGSEGV relatado, PID do app inalterado) |
| 13 | gráficos: SwiftUI/UIKit → display list → Android | SwiftUI: hosts `swiftui_host_*` em C (`swiftui_host.c`) + `SwiftUIView.java`, porte do `canvas-painter.mjs` para `android.graphics.Canvas` (camadas, máscaras, clip, gradientes, traços, texto, matriz de cor); o que não pinta é nomeado no console. UIKit, GLES → EGL e Metal → Vulkan pendentes | _verificado_ para SwiftUI (LabCounter) |
| 14 | `os_unfair_lock`, `pthread_rwlock` Darwin | futex com o layout da libplatform (dono = porta da thread, bit 0 = sem espera) | _verificado_ (objc-threads) |
| 15 | `task_restartable_ranges` (leitura de cache do `objc_msgSend`) | registro de threads guest; `synchronize` manda sinal às outras e o handler move o pc dentro de um intervalo para o endereço de recuperação | chamado e respondido; o desvio de pc ainda não foi exercitado por uma corrida real |

Ranking de dificuldade (subagente de ABI): 1) superfície de frameworks; 2) Swift + Foundation sabor Darwin como
Mach-O; 3) correção da fronteira de ABI em centenas de funções; 4) convivência com a bionic (TSD, tagging, ISA, sinais
do ART); 5) Metal. Os itens 1 e 2 **já estão resolvidos no ios-browser-lab** como dylibs arm64; é isso que torna o
projeto viável aqui.

## O que do ios-browser-lab é reaproveitado

- **Como está**: todas as dylibs arm64 já construídas (`ios-binary/macho/.work/system-image`: libobjc, libc++,
  CoreFoundation, Foundation, ICU, Swift runtime…; `ios-binary/abi/.work/sysroot*`: SwiftUI, Combine, CoreGraphics,
  QuartzCore; `ios-binary/uikit/.work/out`: UIKit), os exemplos e o formato de quadro WCB1.
- **Portar 1:1 para C**: `macho.js`, `fixups.js`, `dyld.js` (dependências, @rpath, export trie, re-exports, ordem de
  init, registro ObjC via `_dyld_objc_notify_register`).
- **Reescrever nativo**: libSystem (2.095 funções implementadas no lab), libdispatch host, hosts `swiftui_host_*` /
  `uikit_host_*`, o painter.
- **Descartar**: o motor AArch64 inteiro.
- Símbolos exclusivos do lab que a libSystem nativa terá de fornecer: `__dyld_lab_register_selector`,
  `__dyld_lab_selrefs_uniqued`, `_lab_foundation_tolerated`, `lab_device_value`, `swiftui_host_*`, `uikit_host_*`.

## Roteiro

1. ✅ **MVP (feito)**: loader Mach-O nativo (chained fixups + dyld info, fat, recusa de cryptid/arm64e/simulador),
   ~300 símbolos de libSystem, TLS, threads, crash → relatório, símbolo ausente → falha pelo nome no primeiro uso,
   APK que roda exemplos embutidos e importa `.ipa`.
2. ✅ **objc-hello (feito)**: `libobjc.A.dylib`, `libc++abi`, `libunwind` e `libsystem_blocks` do lab carregados
   nativamente (dependências, export trie com re-export/resolver, ordinais, membros da libSystem), API do dyld
   (`dyld.c`: callbacks objc v1–4, tabela de seletores do lab, `_dyld_lookup_section_info`, dlopen/dlsym/dladdr…),
   TSD/locks/rwlock/restartable ranges (`platform.c`), heap guest abaixo do limite iOS. `objc-hello` do lab sai igual
   ao esperado; `objc-threads` (8 threads, caches crescendo sob leitura concorrente) igual ao macOS.
3. ✅ **swift-hello (feito)**: `libswiftCore` e `libc++` do lab carregados nativamente; locales (`locale.c`), zona
   malloc padrão, `dispatch_once_f`, `__ulock_wait/wake`, `_availability_version_check` (iOS 27.2 como o aparelho do
   lab), divisão de 128 bits do compiler-rt. `swift-hello` e `swift-lang` do lab saem iguais ao esperado, no CLI e no APK.
4. ✅ **swift-concurrency (feito)**: `libswift_Concurrency` e `libswiftDarwin` do lab carregadas; libdispatch nativa
   (`dispatch.c`, a semântica do `dispatch.js` do lab sobre pthreads: pool de workers, `dispatch_main` estaciona a thread
   principal e a fila main passa ao pool como no macOS, jobs Swift via VTableInvoke em metadata+48, timers numa thread
   do host); parada do processo inteiro quando `exit()` ou uma falha acontece em thread secundária. `swift-concurrency`
   do lab sai igual ao esperado (25/25 no CLI, e no APK); `dispatch-stress` (fila serial FIFO com 8 produtores,
   barreiras, grupos, semáforos, sync, after, timer) igual ao macOS 25/25; `worker-exit` sai com 7 e `worker-crash`
   para pelo nome do SIGSEGV na thread secundária.
5. ✅ **Foundation (feito)**: o system-image inteiro do lab (CoreFoundation, Foundation, ICU, runtime Swift completo)
   carregado nativamente. O que faltou e foi feito: identidade de install-id do dyld (duas dylibs com o mesmo
   `LC_ID_DYLIB` são uma imagem só), membros da libSystem carregados antes de tudo (ciclo libc++ → libc++abi →
   libSystem), objetos OS como classes ObjC (`os_objects.c`), ~250 funções novas de libSystem (`libsystem_more.c`:
   sysctl, confstr, xattrs, uuid, OSAtomic, mach_vm, família `*at`/`renamex_np`…), portas Mach e `mk_timer`
   (`mach_ports.c`) e a SPI `_4CF` da libdispatch para o CFRunLoop, contêiner de app como no iOS (bundle, HOME, `/var`,
   `/tmp`, fuso UTC, umask 022) e caminhos de guest no dyld. `swift-foundation-light` do lab sai igual ao esperado (CLI
   20/20 e APK); a suíte de Foundation do lab passa **160/192** (era 96 no primeiro carregamento); o APK abre `.ipa` com
   frameworks embutidos.
   Segunda rodada (todas as lacunas em sequência): **190/192**. Feito: `getattrlist`/`setattrlist` com data de criação
   (xattr privado), errno e `strerror` Darwin, sockets e `getaddrinfo` (`sockets.c`; connect em loopback síncrono como no
   XNU), `dispatch_data`, `dispatch_block_*`, filas-alvo, simd (`simd.c`), UniformTypeIdentifiers do lab no sysroot,
   handles de os_log com a configuração do aparelho, `os_unfair_lock_lock_with_flags`, `getcwd` em caminho do guest,
   `/System` e `/usr` visíveis ao app (sysroot) com `Info.plist` de framework gerado, busca plana do dyld,
   `vm_remap`, `statfs`, sinais (`signals.c`) e o keychain do Security do lab. Desempenho: workers do dispatch esperam
   ~50 µs antes de dormir; `URL.resourceBytes` de 208 889 bytes (um salto de executor por byte) caiu de 44 s para 6,4 s
   no emulador. Resta: hard link (SELinux do Android nega `link` a apps).
6. **SwiftUI** (feito): o sysroot ganhou SwiftUI, Combine, CoreGraphics, QuartzCore e DeveloperToolsSupport do lab
   (build release: o -O usa Top Byte Ignore, que o arm64 Linux tem) e UIKit/WebKit/SafariServices; dyld responde
   `dyld_program_sdk_at_least` & cia. `native/swiftui_host.c` implementa o contrato `swiftui_host_*` do lab sobre um
   embedder: o do CLI (métricas falsas iguais às do oráculo Node, roteiro de eventos em `IOSRUN_EVENTS`, frames em
   arquivo: `tools/swiftui-cli.sh`) ou o do APK (`jni.c` → `SwiftUIView.java`: `Paint` mede o texto, a view dá tamanho,
   densidade e área segura, cada frame é pintado num `Canvas`, toques viram eventos de ponteiro em pontos). O ritmo é o
   da página do lab: um frame na partida, entrada primeiro, frames quando o grafo pede (`nextUpdate`, 16 ms), senão
   `wait` (o guest dorme num `dispatch_after` da fila principal). Primeiro frame do LabCounter no CLI: idêntico ao
   oráculo, 31,5 ms (1246 ms no emulador do lab). No APK: abre, conta, reseta e fecha. Ainda não: campos de texto (param
   pelo nome em `swiftui_host_text_input_focus`), sombras e blur de camada (nomeados no console),
   mudança de tamanho/rotação depois da partida, gradiente de dois círculos.
   Os 23 exemplos do lab (`tools/swiftui-examples.sh`): o host do UIKit (`uikit_host_*`, no mesmo arquivo e sobre o
   mesmo embedder e fila; o UIKit ganha um frame depois de cada entrada, como na página do lab) fez os dois apps de ciclo
   de vida UIKit rodarem. 14 primeiros frames idênticos ao oráculo, 4 com diferenças só de relógio, 3 que dependem do
   Assets.car. Catálogos: o leitor do lab foi portado para C (`native/car.c`: BOM, CAR, deepmap, seleção de rendição e o
   adaptador `assets-car.mjs`; LZFSE/LZVN do lzfse aberto da Apple, BSD-3-Clause, fixado por `tools/fetch-lzfse.sh`). Conferido
   contra o leitor JS do lab em 57 catálogos (os 54 do corpus `assetscar` + 3 apps de exemplo, `tools/car-check/`): saída
   idêntica byte a byte em 1458 respostas de imagem, 1380 hashes de pixels decodificados, 24 JPEG, 54 HEVC não
   decodificáveis (nomeados), 216 cores, 8 data sets e 450 motivos de `image_why`. Ligado ao `swiftui_host_image_info` /
   `color_info` (catálogo do app, aberto na primeira busca) e ao `uikit_host_car_*` / `image_why` (catálogos de outros
   bundles). Com ele, LabAssets fica idêntico ao oráculo e LabKdf/LabRealistic passam a diferir só no relógio. No APK, o
   op `image` é pintado (nove partes, tile, template por source-in, opacidade) com os pixels que chegam como bitmap
   `car:<id>`. Bitmaps do UIKit (`uikit_host_bitmap`)
   chegam ao `Canvas` do APK. Pegadinha encontrada: `uikit_host_next_event` é `long` no UIKit; devolver `int` -1 virava
   4294967295 ("host event 4294967295") e o app não saía.
7. Processo `:guest` isolado, UIKit, GLES via EGL, áudio via AAudio.
