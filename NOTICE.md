# Avisos de terceiros / Third-party notices

O código deste repositório é MIT (`LICENSE`). O APK também leva:

| Componente | Licença | Onde |
|---|---|---|
| [lzfse](https://github.com/lzfse/lzfse) (decodificador, para o Assets.car), Copyright (c) 2015-2016 Apple Inc. | BSD-3-Clause | compilado em `libiosnative.so` (`tools/fetch-lzfse.sh`) |
| [Phosphor Icons](https://github.com/phosphor-icons/core) 2.1.1, Copyright (c) 2023 Phosphor Icons | MIT | `assets/sf-phosphor.json` (`tools/fetch-phosphor.sh`) |
| O sysroot: o userland iOS de código aberto compilado pelo ios-browser-lab (Swift, objc4, libc++, CoreFoundation, Foundation, ICU, OpenSwiftUI, OpenCombine, zlib, SQLite, libpng, libjpeg-turbo e outros) | Apache-2.0, APSL-2.0, MIT, BSD, Unicode-3.0 e outras, componente a componente | `assets/sysroot`; a lista completa com versões fixadas está em `assets/notices/THIRD_PARTY.md` e os textos das licenças em `assets/notices/licenses.html` |

Nenhum binário, fonte, glifo ou arte proprietária da Apple é distribuído.
