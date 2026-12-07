#!/usr/bin/env bash
# Builds everything into .work/ (gitignored):
#   guests  : synthetic iOS programs (arm64-apple-ios, device builds) + macOS builds of the same sources for expected output
#   iosrun  : the runtime as an Android command-line program (for adb shell testing)
#   apk     : the Android app (runtime as libiosnative.so + Java UI), signed with the debug key
# usage: ./build.sh [guests|cli|sysroot|apk|all]   (default all)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
W="$ROOT/.work"; mkdir -p "$W/guests/ios" "$W/guests/macos" "$W/expected"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
NDK="$(ls -d "$SDK"/ndk/* | sort -V | tail -1)"
CC="$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android29-clang"
BT="$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* | sort -V | tail -1)/android.jar"
CFLAGS=(-O2 -g -Wall -Wno-unused-function -fno-sanitize=shadow-call-stack -fPIC -I"$ROOT"/.work/lzfse/src)
SRCS=("$ROOT"/native/loader.c "$ROOT"/native/libsystem.c "$ROOT"/native/faults.c "$ROOT"/native/session.c "$ROOT"/native/guestheap.c "$ROOT"/native/dyld.c "$ROOT"/native/platform.c "$ROOT"/native/locale.c "$ROOT"/native/dispatch.c "$ROOT"/native/os_objects.c "$ROOT"/native/libsystem_more.c "$ROOT"/native/mach_ports.c "$ROOT"/native/sockets.c "$ROOT"/native/simd.c "$ROOT"/native/signals.c "$ROOT"/native/swiftui_host.c "$ROOT"/native/car.c "$ROOT"/native/tramp.S
      "$ROOT"/.work/lzfse/src/lzfse_decode.c "$ROOT"/.work/lzfse/src/lzfse_decode_base.c "$ROOT"/.work/lzfse/src/lzfse_fse.c "$ROOT"/.work/lzfse/src/lzvn_decode_base.c)
[ -f "$ROOT/.work/lzfse/src/lzfse.h" ] || "$ROOT/tools/fetch-lzfse.sh"
what="${1:-all}"

guests() {
  for d in "$ROOT"/guest/*/; do
    n="$(basename "$d")"
    src="$d/main.c"; extra=()
    if [ -f "$d/main.m" ]; then src="$d/main.m"; extra=(-fno-objc-arc -lobjc); fi   # Objective-C: only libobjc, no Foundation
    xcrun -sdk iphoneos clang -target arm64-apple-ios17.0 -O1 ${extra[@]+"${extra[@]}"} -o "$W/guests/ios/$n" "$src"
    rm -rf "$W/guests/ios/$n.dSYM"
    xcrun -sdk macosx clang -target arm64-apple-macos14.0 -O1 ${extra[@]+"${extra[@]}"} -o "$W/guests/macos/$n" "$src"
    ( cd /tmp && "$W/guests/macos/$n" > "$W/expected/$n.stdout" 2>/dev/null ) || echo "  $n: macOS oracle exited $?" > "$W/expected/$n.status"
  done
  # the browser lab's synthetic c-hello, when that repository is next to this one
  LAB="$ROOT/../ios-browser-lab/ios-binary/examples"
  if [ -f "$LAB/.work/cmds/iphoneos/c-hello" ]; then cp "$LAB/.work/cmds/iphoneos/c-hello" "$W/guests/ios/lab-c-hello"; cp "$LAB/expected/c-hello.stdout" "$W/expected/lab-c-hello.stdout"; fi
  for e in objc-hello swift-hello swift-lang swift-concurrency swift-foundation-light; do
    if [ -f "$LAB/.work/cmds/iphoneos/$e" ]; then cp "$LAB/.work/cmds/iphoneos/$e" "$W/guests/ios/lab-$e"; cp "$LAB/expected/$e.stdout" "$W/expected/lab-$e.stdout"; fi
  done
  echo "guests -> $W/guests/ios"
}

cli() {
  "$CC" "${CFLAGS[@]}" -o "$W/iosrun" "${SRCS[@]}" "$ROOT/native/cli.c" -llog -lm
  echo "cli -> $W/iosrun"
}

# The open runtime's dylibs, as the ios-browser-lab builds them (objc4, libc++abi, libc++, libunwind, libclosure,
# the Swift runtime), at their
# install paths. Lab-built from source; no Apple binary.
sysroot() {
  SI="$ROOT/../ios-browser-lab/ios-binary/macho/.work/system-image/usr/lib"
  # Without a built lab next to this checkout (or with SYSROOT_FROM=site): the lab's published system image, downloaded
  # from its public site at a pinned commit and checked file by file (tools/fetch-sysroot.py)
  if [ "${SYSROOT_FROM:-}" = site ] || [ ! -f "$SI/libobjc.A.dylib" ]; then
    python3 "$ROOT/tools/fetch-sysroot.py" "$W/site-sysroot"
    rm -rf "$W/sysroot"; mkdir -p "$W/sysroot"
    cp -R "$W/site-sysroot/System" "$W/site-sysroot/usr" "$W/site-sysroot/.notices" "$W/sysroot/"
    node "$ROOT/tools/framework-plists.mjs" "$W/site-sysroot/.labjs" "$W/sysroot"
    echo "sysroot -> $W/sysroot (from the lab's site)"
    return 0
  fi
  # the lab's whole system image (all built from open source by the lab): usr/lib and its frameworks, links resolved
  rm -rf "$W/sysroot"; mkdir -p "$W/sysroot"
  cp -RL "$SI/.." "$W/sysroot/usr"
  cp -RL "$SI/../../System" "$W/sysroot/System"
  # the lab's abi front (open source, built by it): SwiftUI (OpenSwiftUI under Apple's ABI name), Combine, CoreGraphics,
  # QuartzCore, DeveloperToolsSupport. The release (-O) build when there is one: it relies on Top Byte Ignore, which arm64
  # Linux gives user space as iOS does. Foundation links Combine too.
  ABIW="$ROOT/../ios-browser-lab/ios-binary/abi/.work"
  # LAB_SWIFTUI_ABI=<another checkout's ios-binary/abi/.work> takes SwiftUI from there (a lab branch not merged yet)
  for fw in SwiftUI Combine CoreGraphics QuartzCore DeveloperToolsSupport; do
    a="$ABIW"; [ "$fw" = SwiftUI ] && [ -n "${LAB_SWIFTUI_ABI:-}" ] && a="$LAB_SWIFTUI_ABI"
    src="$a/sysroot-release/System/Library/Frameworks/$fw.framework"; [ -d "$src" ] || src="$a/sysroot/System/Library/Frameworks/$fw.framework"
    [ -d "$src" ] || continue
    rm -rf "$W/sysroot/System/Library/Frameworks/$fw.framework"; mkdir -p "$W/sysroot/System/Library/Frameworks/$fw.framework"
    for f in "$src"/*; do case "$f" in *.dSYM) ;; *) cp -L "$f" "$W/sysroot/System/Library/Frameworks/$fw.framework/";; esac; done
  done
  # the lab's UIKit front (open source): UIKit, SafariServices, WebKit (SwiftUI links UIKit weakly)
  # LAB_UIKIT=<another checkout's ios-binary/uikit/.work/out> takes UIKit from there (a lab branch not merged yet)
  UIK="${LAB_UIKIT:-$ROOT/../ios-browser-lab/ios-binary/uikit/.work/out}/System/Library/Frameworks"
  for fw in UIKit SafariServices WebKit; do
    [ -f "$UIK/$fw.framework/$fw" ] || continue
    mkdir -p "$W/sysroot/System/Library/Frameworks/$fw.framework"; cp -L "$UIK/$fw.framework/$fw" "$W/sysroot/System/Library/Frameworks/$fw.framework/"
  done
  # UniformTypeIdentifiers: the lab's own build (uikit/src/UniformTypeIdentifiers*), the framework and its Swift overlay
  UTI="$ROOT/../ios-browser-lab/ios-binary/uikit/.work/out"
  [ -f "$UTI/usr/lib/swift/libswiftUniformTypeIdentifiers.dylib" ] && { mkdir -p "$W/sysroot/System/Library/Frameworks/UniformTypeIdentifiers.framework"
    cp -L "$UTI/usr/lib/swift/libswiftUniformTypeIdentifiers.dylib" "$W/sysroot/usr/lib/swift/"
    cp -L "$UTI/System/Library/Frameworks/UniformTypeIdentifiers.framework/UniformTypeIdentifiers" "$W/sysroot/System/Library/Frameworks/UniformTypeIdentifiers.framework/"; }
  node "$ROOT/tools/framework-plists.mjs" "$ROOT/../ios-browser-lab/ios-binary" "$W/sysroot"   # the frameworks' Info.plists, as the lab's device shows them
  echo "sysroot -> $W/sysroot"
}

apk() {
  A="$W/apk"; rm -rf "$A"; mkdir -p "$A/lib/arm64-v8a" "$A/classes" "$A/assets/guests"
  "$CC" "${CFLAGS[@]}" -shared -o "$A/lib/arm64-v8a/libiosnative.so" "${SRCS[@]}" "$ROOT/native/jni.c" -llog -lm -Wl,-z,max-page-size=16384
  cp "$W"/guests/ios/* "$A/assets/guests/"
  "$ROOT/tools/fetch-phosphor.sh" >/dev/null && node "$ROOT/tools/phosphor-pack.mjs" "$W/phosphor/package/assets" "$A/assets/sf-phosphor.json"
  sysroot && cp -R "$W/sysroot" "$A/assets/sysroot"
  javac --release 11 -cp "$PLATFORM" -d "$A/classes" $(find "$ROOT/android/src" -name '*.java')
  "$BT/d8" --release --min-api 29 --lib "$PLATFORM" --output "$A" $(find "$A/classes" -name '*.class')
  # the licenses of what the APK carries: this project's notice, and the sysroot's components when it came from the site
  mkdir -p "$A/assets/notices"; cp "$ROOT/NOTICE.md" "$A/assets/notices/"
  [ -d "$W/sysroot/.notices" ] && cp "$W/sysroot/.notices"/* "$A/assets/notices/" && rm -rf "$A/assets/sysroot/.notices"
  # APK_VERSION_NAME / APK_VERSION_CODE (the release pipeline: the tag and the run number) replace the manifest's
  VER=(); [ -n "${APK_VERSION_NAME:-}" ] && VER=(--version-name "$APK_VERSION_NAME" --version-code "${APK_VERSION_CODE:-1}" --replace-version)
  "$BT/aapt2" link -o "$A/base.apk" --manifest "$ROOT/android/AndroidManifest.xml" -I "$PLATFORM" --min-sdk-version 29 --target-sdk-version 35 ${VER[@]+"${VER[@]}"} -A "$A/assets"
  ( cd "$A" && zip -q base.apk classes.dex lib/arm64-v8a/libiosnative.so )
  "$BT/zipalign" -f -p 16 "$A/base.apk" "$A/aligned.apk"
  # APK_KEYSTORE (+ APK_KEYSTORE_PASS, APK_KEY_ALIAS, APK_KEY_PASS) signs a release; otherwise the debug key, made the
  # way the Android tools make it when there is none
  if [ -n "${APK_KEYSTORE:-}" ]; then
    "$BT/apksigner" sign --ks "$APK_KEYSTORE" --ks-pass env:APK_KEYSTORE_PASS --ks-key-alias "${APK_KEY_ALIAS:-release}" \
      --key-pass env:APK_KEY_PASS --out "$W/ios-native.apk" "$A/aligned.apk"
  else
    DKS="$HOME/.android/debug.keystore"
    [ -f "$DKS" ] || { mkdir -p "$HOME/.android"; keytool -genkeypair -keystore "$DKS" -storepass android -keypass android -alias androiddebugkey \
      -dname "CN=Android Debug,O=Android,C=US" -keyalg RSA -keysize 2048 -validity 10000 >/dev/null 2>&1; }
    "$BT/apksigner" sign --ks "$DKS" --ks-pass pass:android --key-pass pass:android --out "$W/ios-native.apk" "$A/aligned.apk"
  fi
  echo "apk -> $W/ios-native.apk"
}

case "$what" in
  guests) guests;; cli) cli;; sysroot) sysroot;; apk) apk;;
  all) guests; cli; apk;;
  *) echo "usage: $0 [guests|cli|sysroot|apk|all]" >&2; exit 2;;
esac
