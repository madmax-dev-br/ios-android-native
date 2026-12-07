// Packs the Phosphor icons (MIT, tools/fetch-phosphor.sh) that tools/sf-to-phosphor.json names, with their -circle,
// -square and -slash variants, as path data for the APK's SF Symbol painter (SfSymbols.java):
//   node tools/phosphor-pack.mjs <phosphor assets dir> <out.json>
// Output: { map: {sf name: phosphor name}, icons: {phosphor name: {r: [d...], f: [d...]}} } (256 x 256 grid, filled).
import { readFileSync, writeFileSync, existsSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
const [assets, out] = process.argv.slice(2);
const { map } = JSON.parse(readFileSync(join(dirname(fileURLToPath(import.meta.url)), 'sf-to-phosphor.json'), 'utf8'));
const paths = (file) => [...readFileSync(file, 'utf8').matchAll(/<path d="([^"]+)"\/>/g)].map((m) => m[1]);
const icons = {};
const add = (n) => {
  if (icons[n]) return true;
  const r = join(assets, 'regular', `${n}.svg`), f = join(assets, 'fill', `${n}-fill.svg`);
  if (!existsSync(r)) return false;
  icons[n] = { r: paths(r), f: existsSync(f) ? paths(f) : paths(r) };
  return true;
};
for (const n of new Set(Object.values(map))) {
  if (!add(n)) throw new Error(`sf-to-phosphor.json names "${n}", which Phosphor does not have`);
  for (const v of ['circle', 'square', 'slash']) add(`${n}-${v}`);
}
for (const n of ['square', 'circle', 'prohibit']) add(n);   // the resolver's last resorts
writeFileSync(out, JSON.stringify({ map, icons }));
console.log(`sf symbols: ${Object.keys(map).length} names -> ${Object.keys(icons).length} Phosphor icons -> ${out}`);
