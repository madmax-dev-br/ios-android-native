#!/bin/sh
# Runs a SwiftUI .app (pushed to /data/local/tmp/sui) with the CLI's embedder; frames go to /data/local/tmp/frames.
#   tools/swiftui-cli.sh LabCounter [IOSRUN_EVENTS script]
set -e
cd "$(dirname "$0")/.."
adb push .work/iosrun /data/local/tmp/ >/dev/null
adb shell "cd /data/local/tmp; mkdir -p frames; rm -f frames/*; export IOSRUN_SYSROOT=/data/local/tmp/sysroot IOSRUN_ROOT=/data/local/tmp/root IOSRUN_FRAMES_DIR=/data/local/tmp/frames IOSRUN_EVENTS='${2:-}'
  rm -rf root; mkdir root; timeout ${TIMEOUT:-120} ./iosrun sui/$1.app > sui.out 2>&1; echo rc=\$?; grep -v '^\[runtime\]   \|unresolved (fail' sui.out | tail -${TAILN:-12}"
