#!/bin/sh
# Re-runs some of the lab's Foundation tests already pushed by tools/lab-foundation-tests.sh, with a fresh iosrun:
#   tools/lab-test-only.sh s40-url-resource-values m18-file-manager ...
# Prints PASS/FAIL per test and, for a failure, the first lines of the diff and the runtime's last line.
set -e
cd "$(dirname "$0")/.."
adb push .work/iosrun /data/local/tmp/ >/dev/null
for t in "$@"; do
  adb shell "cd /data/local/tmp/labtests; export IOSRUN_SYSROOT=/data/local/tmp/sysroot IOSRUN_ROOT=/data/local/tmp/labtests/root
    b=bin/$t; [ -d bin/$t.app ] && b=bin/$t.app
    rm -rf root; mkdir -p root; set --; if [ -f args/$t.txt ]; then while IFS= read -r a || [ -n \"\$a\" ]; do set -- \"\$@\" \"\$a\"; done < args/$t.txt; fi
    timeout 30 ../iosrun \$b \"\$@\" > out/$t.raw 2> out/$t.err; grep -v '^\[runtime\]' out/$t.raw > out/$t.out
    if cmp -s out/$t.out exp/$t.txt; then echo 'PASS $t'; else echo 'FAIL $t'; diff out/$t.out exp/$t.txt | head -${DIFFN:-8}; grep -E 'stopped after|exited with' out/$t.raw | tail -1; fi"
done
