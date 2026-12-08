#!/usr/bin/env python3
"""Downloads the sysroot (the iOS userland built from open source by the ios-browser-lab: libobjc, libc++, the libSystem
members, the Swift runtime, CoreFoundation, Foundation, ICU and its data, Combine, SwiftUI, UIKit, ...) from the lab's
public site, at a pinned commit, so this project builds without a checkout of the lab next to it.

    tools/fetch-sysroot.py <out dir>          (default .work/site-sysroot)

The site's system image lists every file with its size and sha256 (manifest.json); each file is fetched gzipped,
decompressed and checked against both, and the run stops on any mismatch. Files the site serves from its release
image (the `release` section: SwiftUI, Combine, CoreGraphics, QuartzCore, ...) come from there. The ICU data the site
splits out of libicucore (manifest `served.icuSplit`) is written to /usr/share/icu/, where libicucore reads it.
The device-identity modules the frameworks' Info.plists are made from (tools/framework-plists.mjs) are fetched too,
and the site's third-party notices (THIRD_PARTY.md, licenses.html) into <out>/.notices.
"""
import concurrent.futures, gzip, hashlib, json, os, sys, urllib.request

SITE = 'madmax-dev-br/ios-browser-lab-site'
COMMIT = 'd3ac9933b54fcd9c988a2b081a2a3ed9d4855c4b'   # pinned; change it to take a newer lab build
RAW = f'https://raw.githubusercontent.com/{SITE}/{COMMIT}/engines/binary/runtime'


def get(url, tries=4):
    for i in range(tries):
        try:
            with urllib.request.urlopen(url, timeout=120) as r:
                return r.read()
        except Exception as e:   # a transient network error: try again, then give up by name
            if i == tries - 1:
                raise SystemExit(f'fetch-sysroot: {url}: {e}')


def fetch(job):
    path, entry, image, out = job
    dest = os.path.join(out, path.lstrip('/'))
    if os.path.exists(dest) and os.path.getsize(dest) == entry['size'] and \
            hashlib.sha256(open(dest, 'rb').read()).hexdigest() == entry['sha256']:
        return 0   # already there and intact
    data = gzip.decompress(get(f'{RAW}/{image}{path}.gz'))
    if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']:
        raise SystemExit(f'fetch-sysroot: {path}: size or sha256 differs from the manifest')
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest + '.part', 'wb') as f:
        f.write(data)
    os.replace(dest + '.part', dest)
    return len(data)


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else '.work/site-sysroot')
    manifest = json.loads(get(f'{RAW}/system-image/manifest.json'))
    if manifest.get('format') != 'ios-lab-system-image':
        raise SystemExit('fetch-sysroot: the site manifest is not an ios-lab-system-image')
    jobs = []
    for path, e in manifest['files'].items():
        if e.get('notPublished'):
            continue
        jobs.append((path, e, 'system-image', out))
    for path, e in manifest.get('release', {}).items():
        jobs.append((path, e, 'system-image-release', out))
    total = 0
    with concurrent.futures.ThreadPoolExecutor(16) as pool:
        for n in pool.map(fetch, jobs):
            total += n
    lib = os.path.join(out, '.labjs')   # the device identity, for tools/framework-plists.mjs (not part of the sysroot)
    os.makedirs(lib, exist_ok=True)
    for name in ('device.js', 'framework-bundles.js'):
        with open(os.path.join(lib, name), 'wb') as f:
            f.write(get(f'{RAW}/libsystem/{name}'))
    notices = os.path.join(out, '.notices')   # the components' licenses, shipped with the sysroot (APK assets, releases)
    os.makedirs(notices, exist_ok=True)
    for name in ('THIRD_PARTY.md', 'licenses.html'):
        with open(os.path.join(notices, name), 'wb') as f:
            f.write(get(f'https://raw.githubusercontent.com/{SITE}/{COMMIT}/{name}'))
    with open(os.path.join(notices, 'SOURCE.txt'), 'w') as f:
        f.write(f'System image: https://github.com/{SITE}/tree/{COMMIT}/engines/binary/runtime\n'
                f'Licenses and the sources of the APSL components: https://github.com/{SITE}/tree/{COMMIT}/third-party\n')
    print(f'sysroot from {SITE}@{COMMIT[:12]}: {len(jobs)} files, {total / 1e6:.1f} MB downloaded -> {out}')


if __name__ == '__main__':
    main()
