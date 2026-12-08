# Detalhes técnicos e resultados

App Android que roda o código de máquina de um app iOS (`.ipa` / Mach-O arm64, build de desenvolvimento **não
criptografado**) **direto na CPU arm64 do aparelho**, sem emulação. Irmão do `ios-browser-lab` (que faz o mesmo no
navegador com um motor arm64→wasm). Estudo de viabilidade, projetos existentes e roteiro: [ESTUDO.md](ESTUDO.md).

## Estado (MVP + Objective-C + Swift + Concurrency + Foundation)

- `native/loader.c`: carrega Mach-O arm64 (fat ou não), recusa por nome `cryptid != 0`, arm64e e builds só x86_64 (aceita builds de
  simulador arm64, que usam o mesmo código de máquina e os mesmos nomes de biblioteca, e diz isso na execução);
  carrega as dylibs que o app linka a partir de um *sysroot* (`@rpath`, `@loader_path`, export trie com re-export e
  resolver, ordinais de dois níveis, membros da libSystem), aplica chained fixups ou opcodes dyld-info, roda
  inicializadores na ordem do dyld e `main` numa thread de 8 MB. Nas imagens do runtime (nunca nas do app), cada
  `mrs TPIDRRO_EL0` é desviado para o bloco TSD Darwin da thread.
- `native/guestheap.c`: imagens e heap do guest abaixo do limite de endereço do iOS (o objc4 empacota ponteiros de
  classe em 36 bits).
- `native/dyld.c`: API do dyld (registro objc v1–4, tabela de seletores, seções, imagens, dlopen/dlsym/dladdr).
- `native/platform.c`: TSD Darwin, chaves pthread, `os_unfair_lock`, `pthread_rwlock`, restartable ranges.
- `native/locale.c`: locales e multibyte como o lab os modela (só o locale C, codificação NONE; nomes UTF-8 para
  LC_CTYPE), com a numeração Darwin de categorias e máscaras; as funções `*_l` que a libc++ usa.
- `native/libsystem.c`: ~300 símbolos de libSystem sobre a bionic (stdio, arquivos com tradução de flags e de
  `struct stat`/`dirent`, memória/strings/fortify, math, tempo, pthreads com objetos Darwin, TLS, ctype do Darwin).
- `native/libsystem_more.c`: o resto de libSystem que CoreFoundation/Foundation/ICU usam (identidade do aparelho do
  lab: uid 501 `mobile`, Darwin 27.2.0, 4 CPUs, 4 GiB, páginas de 16 KiB, fuso UTC; `sysctl`, `confstr`, xattrs,
  `uuid_*`, OSAtomic, `mmap` com flags Darwin, `mach_vm_*` e `vm_remap` (trampolins da libobjc), `statfs` do volume do
  aparelho, setenv no heap do guest, handles de os_log com a configuração de log do aparelho, `getattrlist`/`setattrlist`
  com data de criação, o keychain do Security.framework do lab…).
- `native/sockets.c`: sockets BSD com tradução de `sockaddr`, opções, flags e `msghdr` Darwin, `select`/`poll`,
  `getaddrinfo`/`getnameinfo` (localhost como o `/etc/hosts` do iOS), `getifaddrs` com nomes Darwin (`lo0`, `en0`).
- `native/signals.c`: disposições, máscaras por thread e envio ao próprio processo (`raise`, `kill`, `pthread_kill`),
  SIGPIPE do app em escrita sem leitor, `abort` passando por SIGABRT.
- `native/simd.c`: matrizes identidade, inversas `__invert_*` (adjunta/determinante, como o lab) e a matemática vetorial
  `_simd_*_f4/_d2`.
- errno com a numeração Darwin (tradução da bionic na leitura) e os textos de `strerror` do Darwin.
- `native/dispatch.c`: libdispatch sobre pthreads (filas, pool de workers, timers, grupos, semáforos, apply, specifics,
  atributos de QoS, jobs Swift, filas-alvo, `dispatch_block_*`, `dispatch_data`; workers que esperam ~50 µs antes de
  dormir) e a SPI `_4CF` que o CFRunLoop usa (porta da fila main, filas raiz de run loop).
- `native/mach_ports.c`: portas Mach dentro do processo (nomes, port sets, mensagens simples com qlimit e timeout,
  `mk_timer`), o bastante para o CFRunLoop.
- `native/os_objects.c`: objetos OS (`OS_dispatch_queue`, `OS_os_workgroup`…) como classes ObjC, criadas assim que a
  libobjc é mapeada, com retain/release imortais.
- Contêiner de app como no iOS: o executável em `/private/var/containers/Bundle/Application/<uuid>/X.app/X` (é o
  `argv[0]`), o bundle (`X.app` inteiro, de um `.ipa` ou de uma pasta) copiado ao lado; HOME em
  `/private/var/mobile/Containers/Data/Application/<uuid>` com Documents, Library/Caches, Library/Preferences e tmp;
  `/var` e `/tmp` como links; `/System` e `/usr` são o sysroot (somente o sistema, como o volume de sistema do iOS), com
  o `Info.plist` de cada framework gerado como o aparelho do lab mostra. O dyld informa caminhos do guest (`/usr/lib/...`,
  `.../X.app/Frameworks/...`) e, quando a busca de dois níveis falha numa biblioteca carregada, faz a busca plana como o
  dyld (classes que o SDK lista em Foundation e moram no CFNetwork). `getcwd`/`realpath` respondem caminhos do guest.
- `native/tramp.S`: trampolins Darwin-variádicos, `___chkstk_darwin`, thunk de TLV, `setjmp`/`longjmp` (layout do
  lab no `jmp_buf` Darwin; `setjmp`/`sigsetjmp(b, 1)` guardam e restauram a máscara de sinais, `_setjmp` não; teste
  `guest/setjmp`, saída idêntica à do macOS).
- `native/faults.c`: crash do app → relatório (sinal, offset no `__TEXT`, ou nome do símbolo não resolvido).
- Import não implementado → endereço numa região `PROT_NONE`; só falha se for **usado**, e falha pelo nome.
- `android/`: Activity com exemplos embutidos e "Abrir .ipa / Mach-O" (lê `Info.plist` binário/XML).

Resultados no emulador arm64 (Android 16, `untrusted_app`, targetSdk 35):

| teste | resultado |
|---|---|
| `lab-c-hello` (exemplo do ios-browser-lab, sem alteração) | saída idêntica à esperada |
| `native-tour` (variádicos, sscanf, qsort, arquivos, 4 threads, TLS, atexit, exit 3) | saída **idêntica** à do mesmo código no macOS |
| `crash` (null deref) | `SIGSEGV at app __TEXT+0x4018`, app continua vivo |
| `missing` | `called unresolved symbol _acct`; `_getifaddrs` (não chamado) não atrapalha |
| `lab-objc-hello` (exemplo do lab: classe, subclasse, `super`, runtime API) | saída idêntica à esperada, com a libobjc do lab |
| `objc-threads` (8 threads × 20 mil iterações de alloc/retain/release/mensagem, caches crescendo, classe criada em runtime) | saída **idêntica** à do macOS, 5/5 execuções |
| `lab-swift-hello` (exemplo do lab, `libswiftCore` do lab) | saída idêntica à esperada |
| `lab-swift-lang` (structs, enums com payload, genéricos, existenciais, closures, classes com deinit, weak, strings Unicode, erros, Int/Double) | saída idêntica à esperada (35 linhas) |
| `lab-swift-concurrency` (async/await, tasks, actors, `CFRunLoopRun` com CoreFoundation presente) | saída idêntica à esperada, 20/20 |
| `dispatch-stress` (fila serial FIFO com 8 produtores, barreiras, grupos, semáforos, sync, after, timer, `dispatch_main`) | saída idêntica à do macOS, 30/30 |
| `lab-swift-foundation-light` (UUID, Date/Calendar, formatação, JSON Codable, base64, strings) | saída idêntica à esperada, 20/20 no CLI, e no APK |
| suíte de Foundation do lab (`tools/lab-foundation-tests.sh`: 192 programas C/ObjC/Swift com saída esperada) | **190/192** iguais (23 pulados: rede/WebSocket/só-lab); as duas restantes estão abaixo, em Lacunas; no APK, m49 (cookies, cache, keychain), s97 (UTType), s85 (simd), s25 (os_log) e m83 (NSURLProtocol) também saem iguais |
| `m91-bundle-by-identifier` empacotado como `.ipa` no APK | bundle extraído, 3 frameworks por `dlopen`, `Bundle(identifier:)` acha os três: saída idêntica |
| `LabCounter-debug.ipa` (SwiftUI, OpenSwiftUI do lab em release) | no CLI, o primeiro frame (2681 bytes de ops) sai **idêntico** ao do oráculo do lab (`run-app.mjs`), em 31,5 ms; toques roteirizados dão "Count: 1", "Count: 2". No APK, abre na tela (`SwiftUIView`: fontes do Android, op stream pintado num `Canvas`), toques em Increment ×3 + Decrement mostram "Count: 2", Reset volta a 0, CPU ocioso 0,3%, Voltar encerra o app (código 0) e retorna ao console |
| os 23 exemplos do lab (`tools/swiftui-examples.sh`: um frame de cada no CLI, comparado com o oráculo `run-app.mjs`) | **15 idênticos** byte a byte (inclusive os dois apps de ciclo de vida UIKit, LabPerfShape e LabUikitInterop); 6 diferem só no que depende do relógio (um relógio na tela e ângulos derivados dele, o contador `version` do grafo, `nextUpdate`); as imagens e cores do Assets.car vêm de `native/car.c`, o leitor do lab portado para C (igual ao leitor JS em 57 catálogos, `tools/car-check/`); LabNetwork para pelo nome em `_lab_net_start` (o transporte de URLSession do lab, ainda não implementado) quando sua tarefa de rede chega a rodar. No APK: Forms, GesturesAnimation, Graphics, Layout, List (navegação por toque), NavigationDeep, Tabs (troca de aba por toque), PerfShape, Assets e Realistic (imagens do catálogo) abrem e desenham |


Pintura no APK, além do op stream do lab:
- **Idioma**: o app recebe `-AppleLanguages ("pt-BR", ...)` e `-AppleLocale pt_BR` a partir do idioma do Android (`MainActivity.languageArgs`), como faz o Simulador ao rodar com o idioma do aparelho.
- **SF Symbols** nunca são distribuídos: um `symbolPlaceholder` é desenhado com um ícone livre de mesmo sentido, do Phosphor Icons 2.1.1 (MIT, Copyright (c) 2023 Phosphor Icons; baixado e conferido por sha512 em `tools/fetch-phosphor.sh`). A tabela `tools/sf-to-phosphor.json` faz o de-para de 955 nomes SF para 653 ícones; `.fill` usa o peso fill; nomes fora da tabela seguem a gramática do lab (sufixos, `.badge`, contornos `.circle`/`.square`, `.slash`, prefixo mais longo) e, por último, um quadrado reportado pelo nome (`SfSymbols.java`).
- **Sombras** de layer: RenderNode + RenderEffect (cor, blur gaussiano com o sigma do lab, deslocamento), Android 12+ com canvas acelerado; sem isso, reportadas.
- **Liquid Glass**: o SwiftUI do lab marca cada vidro com as ops `glass` (forma, variante, tint, esquema) e `endGlass` em volta do resultado medido (branch `android-liquid-glass` do ios-browser-lab, `GlassBackdropMarker.swift`; a página do lab ignora as marcas e desenha como antes). O APK desenha o vidro a partir do que está atrás (`GlassPainter.java`): o frame até o vidro num RenderNode, lente de borda (AGSL, Android 13+), blur e uma matriz de cor resolvida exatamente dos dois fundos medidos no Simulador (branco e azul), recortado na forma, com tint e aro. Raio do blur e lente: NOT YET MEASURED. Conferido: no vidro do LabShowcase sobre gradiente, o "Normal" sai (184, 204, 255) no APK contra (184, 201, 251) no Simulador; nos exemplos, tirando as ops `glass`/`endGlass`, os frames continuam idênticos aos oráculos. Ainda falta: a barra de abas do UIKit (UITabBarController) e a barra inferior, o campo de busca, a sheet e o menu do SwiftUI ficam com o resultado medido. Os ícones das abas do SwiftUI usam a fonte própria medida no Simulador (engrenagem de 23,7 pt) e `.symbolVariant(.fill)`, que agora chega ao nome do símbolo (`gearshape.fill`); casa e grade saem 1 a 7 pt mais estreitas porque os desenhos do Phosphor têm outra proporção. Na barra de abas do UIKit (UITabBarController), um SF Symbol sai na forma `.fill`, num quadrado de 24⅓ pt a 11⅔ pt do topo da barra, medidos no Simulador (`UITabBar.m` do lab); no APK os ícones do showcase ficam com 19 a 24 pt contra 23 a 25,7 pt no iPhone. Para usar o UIKit de outra cópia do lab: `LAB_UIKIT=<lab>/ios-binary/uikit/.work/out`. Para usar um SwiftUI de outra cópia do lab: `LAB_SWIFTUI_ABI=<lab>/ios-binary/abi/.work ./build.sh`.

Requer Xcode (SDK iPhoneOS), Android SDK com NDK, build-tools e `platforms/android-*`, JDK 17+. Sem gradle. O
sysroot é o system-image do `ios-browser-lab` (libobjc, libc++, libSystem membros, runtime Swift completo,
CoreFoundation, Foundation, ICU com dados, Combine, SwiftUI...), código aberto, nenhum binário da Apple. Vem do lab ao
lado, se estiver construído, ou do site público do lab num commit fixado (`tools/fetch-sysroot.py`: 4361 arquivos,
~130 MB baixados, cada um conferido pelo tamanho e sha256 do manifesto; `SYSROOT_FROM=site` força). Com o sysroot do
site o APK fica com ~45 MB e leva as licenças dos componentes em `assets/notices/`. O app copia o sysroot dos assets
uma vez por instalação.

```bash
./build.sh            # guests + iosrun (CLI) + APK em .work/
./build.sh cli && ./build.sh sysroot && adb push .work/iosrun .work/guests/ios/* /data/local/tmp/ && adb push .work/sysroot /data/local/tmp/sysroot
adb shell 'cd /data/local/tmp && IOSRUN_ROOT=/data/local/tmp/root IOSRUN_SYSROOT=/data/local/tmp/sysroot ./iosrun ./objc-threads'
adb install -r .work/ios-native.apk
```

Suíte de Foundation do lab (precisa do lab com `foundation/.work/tests` construído): `tools/lab-foundation-tests.sh`
→ `.work/labtests/results.txt`. O CLI também aceita uma pasta `X.app` (roda `X.app/X` com o bundle no contêiner).

Para testar um `.ipa` sem o seletor: `adb push X.ipa /sdcard/Android/data/lab.iosnative/files/` e
`adb shell am start -n lab.iosnative/.MainActivity -e run X.ipa`.

Desempenho (medido no emulador, LabRealistic rolando, 2026-12-07): o app gera cada frame em ~0,8 ms e o Java o lê em
~1,9 ms; o resto do tempo é a GPU. O emulador de API 36 cai para SwiftShader (GPU em software, na CPU do Mac) e aí cada
frame leva ~40 ms de GPU; com `emulator -gpu host` (GPU do Mac) o frame fica em ~17 ms (60 fps) quando o Mac está
livre. Meça desempenho com `-gpu host` ou num aparelho. `adb shell input swipe` também entrega toques mais espaçados que um
dedo. Um toque enquanto o app espera uma atualização distante (uma animação de 1 s) agora antecipa o próximo frame
(`h_next_event`: vale o prazo mais cedo).

Campos de texto (SwiftUI e UIKit, `swiftui_host_text_input_focus`): a própria view vira o editor do Android (teclado da
tela ou físico, composição do IME, colar) e devolve o texto como o evento 5 do lab, como o `<input>` da página. O tipo de
teclado, senha, multilinha e a tecla de envio vêm dos flags do campo. Ainda falta: a altura do teclado não é passada ao
app (o teclado cobre o fundo da tela; reportado pelo nome) e a seleção por toque no texto.

Sincronizado com o ios-browser-lab em 2026-12-08 (site `d3ac993` = lab `de01523`, `tools/fetch-sysroot.py`). O sysroot novo
traz o que mudou no UIKit, SwiftUI, runtime Swift, objc e Foundation do lab; do lado do host foram portados:
- **Listas de métodos ordenadas** (patch `0003-lab-system-method-lists` do objc4 do lab): o libobjc ordena no lugar as
  listas de métodos das imagens do sistema, como o construtor do shared cache faz num aparelho. O loader deixa as páginas
  de `__TEXT,__objc_methlist` das imagens do sysroot graváveis (e executáveis quando dividem a página com código); sem isso
  todo programa parava em `libobjc+0x25da8`.
- **Símbolos customizados** de catálogos (`.symbolset`, `uikit_host_symbol_glyph`): `car_symbol_glyph` em `car.c`, port de
  `symbol-glyph.mjs`; nos dois catálogos de teste do lab sai idêntico ao JS em todos os pesos e tamanhos.
- **Imagens HEIF** de catálogos (`'HEIF'` em `RAWD` e `CELM` com compressão hevc): no APK, decodificadas pelo
  `BitmapFactory` do Android (`SwiftUIView.decodeHeif`); na CLI falham pelo nome ao desenhar, como a página sem decodificador
  HEVC. LabHeifImages abre no APK com as quatro imagens.
- **Tela redimensionada** (evento 13 do lab): o APK manda o novo tamanho e a área segura quando a view muda de tamanho
  depois da partida (rotação); `uikit_host_screen` responde também a orientação (0: o UIKit tira do tamanho). Ainda não
  conferido na tela.
- **Seleção de rendição**: a lista "MultiSized Image" de um conjunto de ícones não concorre com as imagens; os layouts de
  ícone do Icon Composer (1019 a 1021) têm nome.
- **Aliases de overlay** (`dyld.js` `ALIASES` do lab): um app que linka `/usr/lib/swift/libswiftX.dylib` sem arquivo liga
  em `X.framework` (CoreGraphics também em libswiftCoreFoundation; os `libswift_DarwinFoundationN` e overlays divididos em
  libswiftDarwin). Fez o LabPerfShape voltar a abrir.

Os 32 exemplos do lab (`tools/swiftui-examples.sh` com oráculos gerados do lab atual, no emulador): todos rodam; 24 primeiros
frames idênticos (com o sysroot anterior eram 14 e o LabCustomFonts não abria); os outros diferem só em `version`/
`nextUpdate` (relógio), nas métricas falsas de fonte da CLI (LabCustomFonts) ou no `transform` do LabGesturesAnimation,
que já diferia antes.

## Regras (herdadas do ios-browser-lab)

- O binário do app roda como está: nunca patchado, nunca caso especial por app; nada específico de app no repositório.
- Binários criptografados (FairPlay, `cryptid != 0`) são recusados. Nenhum binário, fonte ou arte proprietária da Apple.
- Sem sucesso falso: símbolo ausente, instrução ou serviço não suportado falha pelo nome.
- Só código de licença permissiva é linkado (Darling é GPL: só referência). O lzfse da Apple (BSD-3-Clause, Copyright (c) 2015-2016 Apple Inc.) é baixado e fixado por `tools/fetch-lzfse.sh` em `.work/lzfse`, para o leitor de Assets.car.

Lacunas conhecidas: imagens mapeadas não são liberadas entre execuções; stdin vazio; um app por vez. libdispatch
(`native/dispatch.c`) é um subconjunto: filas main/globais/seriais/concorrentes e com alvo, barreiras, sync, after,
grupos, semáforos, apply (sequencial), timers, blocos de dispatch, `dispatch_data` e jobs Swift; outros tipos de source
e dispatch I/O falham pelo nome; objetos nunca são liberados; no máximo 64 workers. Sinais: só para o próprio processo e
a própria thread; `sigaltstack`, `sigsuspend`, `pause`, `sigwait` falham pelo nome; um handler de SIGSEGV/SIGBUS do app é
guardado mas uma falha real ainda para a execução com o relatório. As mensagens de os_log são descartadas (no iOS vão
para o log unificado, não para a saída do app). O keychain fica em memória na CLI (ou no arquivo de `IOSRUN_KEYCHAIN`) e
em `files/keychain.bin` no APK, fora do contêiner.

Falhas da última execução completa da suíte (2):
- `m19-file-links`: hard link. A política SELinux do Android nega `link` a apps (`untrusted_app` em `app_data_file`,
  conferido no APK) e ao shell; `link()` falha com erro em vez de fingir. Limite da plataforma.
- `s73-concurrent-protocol-loads`: uma corrida na primeira cópia de bloco do dispatch (uma thread via `_Block_copy` sem
  `_Block_release`); corrigida depois da execução completa e conferida isoladamente, 5/5 (a suíte inteira não foi
  rodada de novo).

Nota: as 11 falhas antes atribuídas ao build do lab (`NSURLProtocol`, `NSURLSession`, `NSCache`…) eram deste runtime: o
SDK lista essas classes em Foundation e elas moram no CFNetwork do lab; faltava a busca plana do dyld quando a busca de
dois níveis falha.

`exit()` ou falha em qualquer thread encerra o processo inteiro (as outras threads são desenroladas por um sinal só
quando estão em código do guest, ou nos pontos de espera do runtime), como no iOS.

## Licença

MIT (`LICENSE`). Dependências baixadas no build, não incluídas no repositório: lzfse (BSD-3-Clause,
`tools/fetch-lzfse.sh`) e os ícones Phosphor (MIT, `tools/fetch-phosphor.sh`).
