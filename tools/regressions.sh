#!/bin/sh
# Runs the runtime's own regression guests (pushed to /data/local/tmp/g, expected stdout in /data/local/tmp/exp/<t>.stdout
# and the macOS oracle's exit status in <t>.status) with a fresh iosrun, N times each (default 1):  tools/regressions.sh [N]
# Prints, per guest, how many runs had the expected stdout, the last exit code, the oracle's, and the runtime's last line.
set -e
cd "$(dirname "$0")/.."
adb push .work/iosrun /data/local/tmp/ >/dev/null
cat > .work/regressions-device.sh <<'DEV'
cd /data/local/tmp
export IOSRUN_SYSROOT=/data/local/tmp/sysroot IOSRUN_ROOT=/data/local/tmp/root
n=${1:-1}
for g in g/*; do
  t=${g#g/}; ok=0; i=0
  while [ $i -lt $n ]; do
    i=$((i+1)); rm -rf root; mkdir -p root
    timeout 60 ./iosrun $g > reg.out 2>/dev/null; rc=$?
    grep -v '^\[runtime\]' reg.out > reg.stdout
    cmp -s reg.stdout exp/$t.stdout && ok=$((ok+1))
  done
  oracle=0; [ -f exp/$t.status ] && oracle=$(sed 's/.*exited //' exp/$t.status)
  echo "$t stdout $ok/$n rc=$rc oracle=$oracle | $(grep -E 'stopped after|exited with' reg.out | tail -1 | sed 's/^.runtime. ---- //; s/ ----$//')"
done
DEV
adb push .work/regressions-device.sh /data/local/tmp/ >/dev/null
adb shell sh /data/local/tmp/regressions-device.sh "${1:-1}"
