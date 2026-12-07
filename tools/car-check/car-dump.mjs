// The ios-browser-lab reader's answers for a catalog, in car-dump.c's format:  node car-dump.mjs <lab ios-binary dir> <Assets.car>
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
const [lab, file] = process.argv.slice(2);
const { createCarAssets } = await import(pathToFileURL(`${lab}/abi/host-additions/assets-car.mjs`).href);
const fnv = (p) => { let h = 1469598103934665603n; for (const x of p) { h ^= BigInt(x); h = (h * 1099511628211n) & 0xffffffffffffffffn; } return h.toString(16).padStart(16, '0'); };
const num = (v) => ' ' + (v + 0).toFixed(9);
let a;
try { a = createCarAssets(readFileSync(file)); } catch (e) { console.log(`OPEN-ERROR ${e.message}`); process.exit(0); }
const out = [];
for (const nm of a.car.facets.keys()) {
  for (const dark of [false, true]) for (const s of [1, 2, 3]) {
    const r = a.image(nm, s, dark);
    let line = `I ${nm} ${dark ? 1 : 0} ${s}:`;
    if (r) {
      line += r.map(num).join('');
      const rend = a.car.select(nm, { idiom: 'phone', scale: s, appearance: dark ? 'dark' : 'light', gamut: 'P3' });
      try { const d = a.car.decodeImage(rend); line += ` | ${d.width}x${d.height} ${fnv(d.rgba)}`; }
      catch { const e = a.encoded(r[0]); line += e ? ` | encoded ${e.bytes.length}` : ' | ERR'; }
    } else line += ' none';
    out.push(line, `W ${nm} ${dark ? 1 : 0} ${s}: ${a.why(nm, s, dark) ?? '-'}`);
  }
  for (const dark of [false, true]) for (const g of [0, 1]) {
    const c = a.color(nm, dark, g ? 'sRGB' : 'P3');
    out.push(`C ${nm} ${dark ? 1 : 0} ${g}:` + (c ? c.map(num).join('') : ' none'));
  }
  const d = a.data(nm);
  out.push(d ? `D ${nm}: ${d.bytes.length} ${fnv(d.bytes)} ${d.uti}` : `D ${nm}: none`);
}
console.log(out.join('\n'));
