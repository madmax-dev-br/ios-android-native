#!/bin/sh
# Apple's open-source LZFSE/LZVN (BSD-3-Clause, Copyright (c) 2015-2016 Apple Inc.), pinned, into .work/lzfse:
# native/car.c decodes asset catalogs with its decoder (lzfse_decode*.c, lzfse_fse.c, lzvn_decode_base.c).
set -e
cd "$(dirname "$0")/.."
SHA=e634ca58b4821d9f3d560cdc6df5dec02ffc93fd
[ -d .work/lzfse/.git ] || git clone -q https://github.com/lzfse/lzfse.git .work/lzfse
git -C .work/lzfse checkout -q "$SHA"
echo "lzfse $SHA"
