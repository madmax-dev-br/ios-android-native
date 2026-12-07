<div align="center">

# iOS Native Lab

**Apps iOS rodando direto na CPU do Android, sem emulação.**

Um carregador de Mach-O e uma camada de ABI Darwin que executam o código de máquina arm64 de um `.ipa`
nativamente num aparelho Android arm64, com SwiftUI, Foundation, Swift Concurrency e o teclado do Android.

![Licença MIT](https://img.shields.io/badge/licen%C3%A7a-MIT-blue)
![Android arm64](https://img.shields.io/badge/Android-arm64--v8a-3DDC84?logo=android&logoColor=white)
![C e Java](https://img.shields.io/badge/c%C3%B3digo-C%20%C2%B7%20Java%20%C2%B7%20asm-555)
![Sem emulação](https://img.shields.io/badge/emula%C3%A7%C3%A3o-nenhuma-orange)

<table>
  <tr>
    <td align="center"><img src="docs/images/swiftui-home.png" width="200" alt="App SwiftUI com lista, cartões e barra de abas"><br><sub>SwiftUI: lista, cartões, abas</sub></td>
    <td align="center"><img src="docs/images/liquid-glass.png" width="200" alt="Botões de Liquid Glass sobre um gradiente"><br><sub>Liquid Glass sobre o fundo real</sub></td>
    <td align="center"><img src="docs/images/text-input.png" width="200" alt="Tela de ajustes com campo de texto preenchido"><br><sub>Campos com o teclado do Android</sub></td>
    <td align="center"><img src="docs/images/console.png" width="200" alt="Console com a saída de um programa Swift"><br><sub>Swift + Foundation no console</sub></td>
  </tr>
</table>

</div>

---

## A ideia

Um iPhone e um Android moderno falam a **mesma língua de máquina**: AArch64. O que os separa não é a CPU, é
tudo em volta dela: o formato do executável (Mach-O e ELF), o carregador dinâmico (dyld e linker da bionic), a
biblioteca C (libSystem e bionic), as convenções de chamada e as estruturas do kernel (XNU e Linux).

Este projeto **não traduz nem interpreta instruções**. Ele carrega o Mach-O na memória, liga os símbolos que o
app importa e pula para o `main` do app. Daí em diante, o código do app roda na CPU como rodaria num iPhone.
Cada chamada ao "sistema" cai numa camada que responde como o iOS responde, montada sobre o Android.

> O que o app vê (versão do sistema, caminhos do contêiner, `errno`, `sysctl`, `struct stat`) é o de um
> iPhone. O que está por baixo é Linux e bionic.

## Arquitetura

```mermaid
flowchart TB
    subgraph APP["📱 App iOS: .ipa, Mach-O arm64, sem nenhuma alteração"]
        direction LR
        A1["Swift"] ~~~ A2["Objective-C"] ~~~ A3["C / C++"]
    end

    subgraph SYS["🧩 Sysroot: frameworks de código aberto, compilados como dylibs Darwin"]
        direction LR
        S1["SwiftUI · UIKit"] ~~~ S2["Foundation · CoreFoundation · ICU"] ~~~ S3["Swift runtime · libobjc · libc++"]
    end

    subgraph RT["⚙️ Runtime nativo: native/, em C e assembly"]
        direction LR
        L["loader · dyld<br/>Mach-O, fixups, binding"] ~~~ D["libSystem<br/>sobre a bionic"] ~~~ Q["GCD · portas Mach<br/>TSD · locks"] ~~~ H["ponte de UI<br/>frames · toques · texto"]
    end

    subgraph AND["🤖 Android"]
        direction LR
        J["SwiftUIView<br/>Canvas · RenderNode · AGSL"] ~~~ B["bionic · kernel Linux"]
    end

    APP -->|"chama"| SYS
    SYS -->|"libSystem, GCD, Mach, TSD"| RT
    RT <-->|"syscalls e libc · frames e eventos por JNI"| AND
```

### 1. Carregar: `loader.c`, `dyld.c`

O carregador lê o Mach-O (fat ou não) e **recusa pelo nome** o que não deve rodar: binários criptografados
(`cryptid != 0`), arm64e e builds só para Intel (x86_64). Builds de **aparelho e de simulador arm64** rodam do mesmo
jeito: o simulador usa o mesmo código de máquina, o mesmo formato e os mesmos nomes de biblioteca. Depois o
carregador faz o trabalho do dyld:

- mapeia os segmentos **abaixo do limite de endereço do iOS**, porque o objc4 guarda ponteiros de classe em 36 bits
  (`guestheap.c`);
- resolve as dylibs pelo sysroot (`@rpath`, `@loader_path`, export trie com re-exports e resolvers, ordinais de dois
  níveis e a busca plana quando ela falha);
- aplica chained fixups ou opcodes dyld-info, registra as imagens no runtime ObjC e roda os inicializadores na ordem
  do dyld;
- chama o `main` numa thread de 8 MB, dentro de um contêiner com os caminhos do iOS
  (`/private/var/containers/Bundle/Application/<uuid>/X.app`).

Um import que ninguém implementa aponta para uma página `PROT_NONE`. O app só falha **se chamar** a função, e a
falha diz o nome do símbolo.

### 2. Falar Darwin: a camada de ABI

| Diferença | Darwin (iOS) | Android | Como é resolvida |
|---|---|---|---|
| Ponteiro da thread | `mrs TPIDRRO_EL0` aponta para o bloco TSD | vale 0 para o usuário | nas imagens do runtime (nunca nas do app), cada `mrs` é desviado para o TSD Darwin da thread |
| Argumentos variádicos | todos na pilha | registradores, conforme a AAPCS64 | trampolins em `tramp.S` reempacotam a chamada |
| `errno`, flags, structs | numeração e layouts do Darwin | os do Linux | tradução na fronteira: `open`, `stat`, `dirent`, `sockaddr`, `msghdr`, `mmap`… |
| Locks e TSD | `os_unfair_lock`, chaves pthread Darwin | futex | `platform.c` com o layout da libplatform |
| GCD | libdispatch do sistema | não existe | `dispatch.c`: filas, workers, timers, grupos, semáforos, jobs Swift |
| Portas Mach | XNU | não existem | `mach_ports.c`: portas no próprio processo, o bastante para o CFRunLoop |
| Identidade do aparelho | iPhone | Android | um só lugar: iOS 27.2, Darwin 27.2.0, uid 501 `mobile`, páginas de 16 KiB |

São quase 800 símbolos de libSystem implementados sobre a bionic (`libsystem.c`, `libsystem_more.c`,
`sockets.c`, `signals.c`, `locale.c`, `simd.c`), além de objetos OS como classes ObjC (`os_objects.c`) e
relatórios de crash com o offset no `__TEXT` do app (`faults.c`).

### 3. Desenhar: do grafo do SwiftUI ao `Canvas` do Android

A interface vem do SwiftUI de código aberto do projeto irmão, compilado como dylib com o nome e a ABI do framework
da Apple. Ele calcula grafo, layout e display list como o SwiftUI faz e entrega cada frame como uma lista de
operações de desenho. O APK pinta essa lista com o pipeline acelerado do Android.

```mermaid
sequenceDiagram
    autonumber
    participant U as Toque / teclado
    participant V as SwiftUIView (Java)
    participant H as swiftui_host.c
    participant G as SwiftUI do app (guest)
    U->>V: MotionEvent / InputConnection
    V->>H: nativeEvent · nativeText (JNI)
    H->>G: next_event: ponteiro, texto, frame
    G->>G: grafo → layout → display list
    G->>H: present(ops)  ~0,8 ms
    H->>V: present(json) → Frame.parse  ~1,9 ms
    V->>V: onDraw: Canvas + RenderNode (GPU)
```

No caminho de pintura:

- **Liquid Glass** é desenhado a partir do que está de fato atrás dele. O frame até o vidro vira um `RenderNode`,
  que passa por uma lente de borda (AGSL), um blur e uma matriz de cor resolvida a partir das medições no Simulador
  (`GlassPainter.java`).
- **SF Symbols nunca são distribuídos.** Cada símbolo vira um ícone livre de mesmo sentido do
  [Phosphor](https://phosphoricons.com) (MIT): 955 nomes SF mapeados para 653 ícones (`tools/sf-to-phosphor.json`).
- **Sombras** usam `RenderEffect`.
- **Texto** usa as fontes do Android, medidas pelo próprio `Paint`.
- **Imagens e cores** vêm do `Assets.car` do app, lido por `car.c`.
- **Campos de texto**: a view vira o editor do Android (teclado da tela ou físico, IME, colar). O que é digitado
  volta ao app pelo mesmo evento que a versão web usa.

## O que já roda

| Programa | Resultado |
|---|---|
| C, Objective-C (8 threads × 20 mil mensagens), Swift (genéricos, existenciais, closures, weak) | saída **idêntica** à do mesmo código no macOS |
| Swift Concurrency (async/await, actors, `CFRunLoopRun`) e libdispatch sob estresse | idêntica, 20 de 20 e 30 de 30 execuções |
| Suíte de Foundation do projeto irmão: 192 programas C, ObjC e Swift | **190 de 192** iguais |
| 23 apps SwiftUI de exemplo: primeiro frame comparado com o oráculo | idênticos byte a byte, exceto o que depende do relógio e das marcas de vidro |
| SwiftUI no APK: navegação, abas, listas, formulários, gestos, imagens, vidro, texto | abrem, desenham e respondem ao toque |
| Os mesmos 20 exemplos compilados para o **simulador** (arm64) | rodam; 15 com o primeiro frame idêntico ao do build de aparelho, os outros diferem só no relógio |

Desempenho, rolando uma lista com cartões e vidro: o app gera cada frame em **~0,8 ms** de CPU, e o Android pinta
a 60 fps com a GPU. Os números e as condições de cada medição estão em [docs/DETALHES.md](docs/DETALHES.md).

## Compilar e rodar

**Só quer usar?** Baixe o APK pronto na página de [Releases](https://github.com/madmax-dev-br/ios-android-native/releases/latest)
e instale num Android arm64 (Android 10 ou mais novo): `adb install -r ios-native-lab-<versão>.apk`, ou abra o
arquivo no próprio aparelho.

**Requisitos para compilar:** Xcode (SDK iPhoneOS), Android SDK com NDK e build-tools, JDK 17+, Node e Python 3.
Não usa Gradle.

O sysroot (as bibliotecas de código aberto já compiladas: libobjc, Swift, Foundation, ICU, SwiftUI...) é baixado do
site público do [ios-browser-lab](https://github.com/madmax-dev-br/ios-browser-lab-site) num commit fixado
(`tools/fetch-sysroot.py`), cada arquivo conferido pelo sha256. Com o projeto `ios-browser-lab` construído ao lado
deste, o build usa o sysroot dele; `SYSROOT_FROM=site` força o download.

```bash
./build.sh                      # programas de teste + iosrun (CLI) + APK, tudo em .work/
adb install -r .work/ios-native.apk
```

Abrir um `.ipa` (build de desenvolvimento, não criptografado):

```bash
adb push MeuApp.ipa /sdcard/Android/data/lab.iosnative/files/
adb shell am start -n lab.iosnative/.MainActivity -e run MeuApp.ipa
```

Um build de **simulador** (arm64) não tem `.ipa`, só a pasta `MeuApp.app`: compacte a pasta (no Finder ou com
`zip -r`) e abra o `.zip` do mesmo jeito, ou pelo botão "Abrir" do app:

```bash
ditto -c -k --keepParent Build/Products/Debug-iphonesimulator/MeuApp.app MeuApp.zip
adb push MeuApp.zip /sdcard/Android/data/lab.iosnative/files/
adb shell am start -n lab.iosnative/.MainActivity -e run MeuApp.zip
```

Rodar um programa pela linha de comando do aparelho:

```bash
./build.sh cli && ./build.sh sysroot
adb push .work/iosrun .work/guests/ios/* /data/local/tmp/ && adb push .work/sysroot /data/local/tmp/sysroot
adb shell 'cd /data/local/tmp && IOSRUN_ROOT=/data/local/tmp/root IOSRUN_SYSROOT=/data/local/tmp/sysroot ./iosrun ./objc-threads'
```

As suítes ficam em `tools/`: `regressions.sh`, `swiftui-examples.sh` e `lab-foundation-tests.sh`.

**Releases:** um tag `v*` (`git tag v0.2.0 && git push origin v0.2.0`) dispara `.github/workflows/release.yml`, que
compila tudo num runner macOS, assina o APK (com a chave de release dos secrets do repositório, se houver; senão com uma chave de debug, e aí
cada versão nova pede desinstalar a anterior) e publica o APK, o
`iosrun` e as licenças na página de Releases.

## Estrutura

```
native/      runtime: loader, dyld, libSystem, dispatch, portas Mach, sinais, sockets, ponte SwiftUI/JNI
android/     o APK: MainActivity (console e seletor de .ipa), SwiftUIView, GlassPainter, SfSymbols
guest/       programas de teste em C/ObjC compilados para iOS (e para macOS, como referência)
tools/       suítes de teste, leitor de Assets.car, mapa de SF Symbols para Phosphor, downloads fixados
docs/        ESTUDO.md (viabilidade e roteiro) e DETALHES.md (cada módulo, resultados, lacunas)
```

## Princípios

- **O binário do app roda como está.** Ele nunca é alterado, e nenhum app tem caso especial.
- **Nada da Apple é distribuído.** Nenhum framework, fonte, glifo ou arte proprietária, e binários
  criptografados (FairPlay) são recusados.
- **Sem sucesso falso.** Símbolo ausente, serviço ou recurso não suportado falha ou é reportado **pelo nome**.
- **Só licenças permissivas** (MIT, BSD, Apache). Código GPL serve só de referência.

## Limitações

- Só builds de desenvolvimento, sem criptografia, de arm64 (aparelho ou simulador; não arm64e nem x86_64).
- Um app por vez, e as imagens não são liberadas entre execuções.
- Partes do sistema ainda faltam e falham pelo nome: rede do URLSession, alguns tipos de dispatch source, dispatch
  I/O, `sigaltstack`.
- Algumas superfícies de vidro (busca, sheet, menu e barras do UIKit) ainda usam a cor medida em vez do fundo real.
- O app não recebe a altura do teclado, e não dá para selecionar texto tocando nele.

A lista completa está em [docs/DETALHES.md](docs/DETALHES.md).

## Licença

[MIT](LICENSE). Dependências baixadas no build e não incluídas aqui: [lzfse](https://github.com/lzfse/lzfse)
(BSD-3-Clause, `tools/fetch-lzfse.sh`) e [Phosphor Icons](https://github.com/phosphor-icons/core)
(MIT, `tools/fetch-phosphor.sh`).

<sub>iOS, SwiftUI, Liquid Glass e SF Symbols são marcas da Apple Inc. Este projeto não tem relação com a Apple.</sub>
