#!/bin/sh
# Runs every example app of the ios-browser-lab (examples/.work/apps/iphoneos-debug/*.app) for one frame with the CLI's
# embedder on the device, and compares each first frame with the lab's oracle (abi/run-app.mjs, release SwiftUI):
#   tools/swiftui-examples.sh [oracle dir]   (the dir is filled with <App>.json oracle frames when an app has none yet)
# Prints, per app: the exit, and IDENTICAL / DIFF (the fields that differ) / no-oracle.
set -e
cd "$(dirname "$0")/.."
LAB=../ios-browser-lab/ios-binary
APPS=$LAB/examples/.work/apps/iphoneos-debug
OR=${1:-.work/swiftui-oracles}; mkdir -p "$OR" .work/swiftui-native
for a in "$APPS"/*.app; do n=$(basename "$a" .app)
  [ -s "$OR/$n.json" ] || (cd $LAB/abi && SWIFTUI_CONFIG=release timeout 600 node run-app.mjs --tcache --out "$OLDPWD/$OR/$n.json" "$a" >/dev/null 2>&1) || true
  adb shell "[ -d /data/local/tmp/sui/$n.app ]" || adb push "$a" /data/local/tmp/sui/ >/dev/null
done
adb push .work/iosrun /data/local/tmp/ >/dev/null
adb shell 'cd /data/local/tmp; export IOSRUN_SYSROOT=/data/local/tmp/sysroot IOSRUN_ROOT=/data/local/tmp/root IOSRUN_EVENTS="frame@0;quit"; rm -rf suiout; mkdir suiout
  for d in sui/*.app; do a=$(basename $d .app); rm -rf root frames; mkdir root frames; IOSRUN_FRAMES_DIR=/data/local/tmp/frames timeout 90 ./iosrun $d > suiout/$a.out 2>&1; echo $? > suiout/$a.rc; cp frames/frame-001.json suiout/$a.json 2>/dev/null; done' 
rm -rf .work/swiftui-native; adb pull /data/local/tmp/suiout .work/swiftui-native >/dev/null
python3 - "$OR" .work/swiftui-native <<'PY'
import json, os, sys
orc, nat = sys.argv[1], sys.argv[2]
def diff(a, b, p, out):
    if type(a) != type(b): out.append(p); return
    if isinstance(a, dict):
        for k in set(a) | set(b):
            if k not in a or k not in b: out.append(p + "." + k)
            else: diff(a[k], b[k], p + "." + k, out)
    elif isinstance(a, list):
        if len(a) != len(b): out.append(p + " (length)")
        for i, (x, y) in enumerate(zip(a, b)): diff(x, y, f"{p}[{i}]", out)
    elif a != b: out.append(p)
for f in sorted(os.listdir(nat)):
    if not f.endswith(".rc"): continue
    n = f[:-3]; rc = open(f"{nat}/{f}").read().strip()
    nj, oj = f"{nat}/{n}.json", f"{orc}/{n}.json"
    if not os.path.exists(nj): print(f"{n} rc={rc} no frame: {[l for l in open(f'{nat}/{n}.out') if 'stopped' in l][-1:]}"); continue
    if not os.path.exists(oj) or not os.path.getsize(oj): print(f"{n} rc={rc} no-oracle"); continue
    a, b = json.load(open(nj)), json.load(open(oj))
    out = []; diff(a, b, "", out)
    print(f"{n} rc={rc} " + ("IDENTICAL" if not out else f"DIFF {len(out)} fields: {', '.join(out[:4])}"))
PY
