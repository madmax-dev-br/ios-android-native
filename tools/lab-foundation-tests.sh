#!/usr/bin/env bash
# Runs the ios-browser-lab's Foundation test programs (foundation/.work/tests/ios, built by its tests/build.sh) natively on
# a connected arm64 Android device or emulator, and compares each one's stdout with the lab's macOS oracle
# (foundation/tests/expected/<name>.txt). Tests that need the lab's fake network, websocket server, repeated launches
# or a kill timer, and the lab-only ones, are left out (listed as SKIP). Results go to .work/labtests/results.txt.
#   tools/lab-foundation-tests.sh [name-substring...]
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LT="$ROOT/../ios-browser-lab/ios-binary/foundation"; IOS="$LT/.work/tests/ios"; T="$LT/tests"
W="$ROOT/.work/labtests"; rm -rf "$W"; mkdir -p "$W/bin" "$W/exp" "$W/args"
skip=0; n=0
for exp in "$T"/expected/*.txt; do
  name="$(basename "${exp%.txt}")"
  if [ $# -gt 0 ]; then ok=0; for s in "$@"; do case "$name" in *"$s"*) ok=1;; esac; done; [ $ok = 1 ] || continue; fi
  if [ -f "$T/net/$name.json" ] || [ -f "$T/ws/$name.txt" ] || [ -f "$T/runs/$name.txt" ] || [ -f "$T/kill/$name.txt" ] || [ -f "$T/lab-only/$name.txt" ] || { [ ! -f "$IOS/$name" ] && [ ! -d "$IOS/$name.app" ]; }; then
    echo "SKIP $name"; skip=$((skip+1)); continue; fi
  if [ -d "$IOS/$name.app" ]; then cp -RL "$IOS/$name.app" "$W/bin/$name.app"; else cp "$IOS/$name" "$W/bin/"; fi; cp "$exp" "$W/exp/"; [ -f "$T/args/$name.txt" ] && cp "$T/args/$name.txt" "$W/args/"; n=$((n+1))
done
cat > "$W/run.sh" <<'DEV'
cd /data/local/tmp/labtests
export IOSRUN_SYSROOT=/data/local/tmp/sysroot
: > results.txt
for b in bin/*; do
  name=${b#bin/}; name=${name%.app}; rm -rf root; mkdir -p root; export IOSRUN_ROOT=/data/local/tmp/labtests/root
  set --; if [ -f args/$name.txt ]; then while IFS= read -r a || [ -n "$a" ]; do set -- "$@" "$a"; done < args/$name.txt; fi
  timeout 30 ../iosrun "$b" "$@" > out/$name.raw 2> out/$name.err; rc=$?
  grep -v '^\[runtime\]' out/$name.raw > out/$name.out
  if cmp -s out/$name.out exp/$name.txt; then echo "PASS $name" >> results.txt
  else echo "FAIL $name rc=$rc $(grep -m1 -E 'stopped after|exited with' out/$name.raw | sed 's/^\[runtime\] ---- //; s/ ----$//')" >> results.txt; fi
done
DEV
adb shell rm -rf /data/local/tmp/labtests >/dev/null; adb push "$W" /data/local/tmp/labtests >/dev/null; adb shell mkdir -p /data/local/tmp/labtests/out
adb shell sh /data/local/tmp/labtests/run.sh
adb pull /data/local/tmp/labtests/results.txt "$W/results.txt" >/dev/null; adb pull /data/local/tmp/labtests/out "$W/" >/dev/null
echo "$(grep -c '^PASS' "$W/results.txt") passed, $(grep -c '^FAIL' "$W/results.txt") failed of $n run; $skip skipped"
