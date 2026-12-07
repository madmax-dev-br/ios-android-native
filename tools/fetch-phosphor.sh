#!/bin/sh
# Phosphor Icons (MIT, Copyright (c) 2023 Phosphor Icons), pinned, into .work/phosphor: the free icons the APK draws for
# SF Symbol names (tools/sf-to-phosphor.json maps them; tools/sf-symbols-json.mjs packs the ones it names).
set -e
cd "$(dirname "$0")/.."
V=2.1.1
SHA=sha512-v4ARvrip4qBCImOE5rmPUylOEK4iiED9ZyKjcvzuezqMaiRASCHKcRIuvvxL/twvLpkfnEODCOJp5dM4eZilxQ==
if [ ! -f .work/phosphor/package/package.json ]; then
  rm -rf .work/phosphor; mkdir -p .work/phosphor
  curl -fsSL "https://registry.npmjs.org/@phosphor-icons/core/-/core-$V.tgz" -o .work/phosphor/core.tgz
  got="sha512-$(openssl dgst -sha512 -binary .work/phosphor/core.tgz | base64 | tr -d '\n')"
  [ "$got" = "$SHA" ] || { echo "phosphor: checksum mismatch ($got)"; exit 1; }
  tar -xzf .work/phosphor/core.tgz -C .work/phosphor
fi
echo "phosphor $V"
