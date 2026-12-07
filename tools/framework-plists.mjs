// Writes the Info.plist of each system framework in a sysroot, as the ios-browser-lab's device shows them: the bundle keys
// from the lab's libsystem/framework-bundles.js (measured) and the versions from its one device identity (device.js).
//   node tools/framework-plists.mjs <lab ios-binary dir, or a folder holding device.js and framework-bundles.js> <sysroot>
import { readdirSync, existsSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
const [lab, root] = process.argv.slice(2);
const lib = existsSync(join(lab, 'macho/libsystem/device.js')) ? join(lab, 'macho/libsystem') : lab;   // a lab's ios-binary, or a folder with the two modules (tools/fetch-sysroot.py)
const { DEFAULT_DEVICE, frameworkInfoPlist } = await import(pathToFileURL(join(lib, 'device.js')));
const { FRAMEWORK_BUNDLES } = await import(pathToFileURL(join(lib, 'framework-bundles.js')));
const dir = join(root, 'System/Library/Frameworks');
let n = 0;
for (const e of existsSync(dir) ? readdirSync(dir) : []) {
  if (!e.endsWith('.framework')) continue;
  const name = e.slice(0, -'.framework'.length), b = FRAMEWORK_BUNDLES.get(name);
  if (!b?.identifier || existsSync(join(dir, e, 'Info.plist'))) continue;
  writeFileSync(join(dir, e, 'Info.plist'), frameworkInfoPlist(DEFAULT_DEVICE, name, b)); n++;
}
console.log(`framework Info.plists: ${n}`);
