// Runs a filter set through exec, execAsync and both template renderers on two builds and prints
// every case whose result differs. Usage: node benchmarks/behaviour-diff.js <libA> <libB>
const [libA, libB] = process.argv.slice(2);
const input = {
  n: 1.5, big: 12345678901234567890, int: 42, neg: -0, small: 1e-7, f: 0.1, lit: 1.0,
  s: 'héllo ✓ "q"', arr: [3, 1, 2], obj: { b: 1, a: 2, 10: 'x', 2: 'y' }, nul: null, t: true,
};
const FILTERS = [
  '.', '.n', '.big', '.int', '.neg', '.small', '.f + 0.2', '.lit', '1.000', '1.0', '100000000000000000000',
  '12345678901234567890', '3.14159265358979323846', '1e1000', '-1e1000', 'nan', 'infinite', '-infinite',
  '[nan, infinite]', '{a: nan}', '.big | tostring', '.n | tostring', '1.000 | tostring', '100000000000000000000 | tostring',
  '"\\(.big) \\(.n) \\(1.000) \\(.f + 0.2)"', '.int | tojson', '[.big, .big + 1]', '.big == 12345678901234567890',
  '.s', '.s | length', '.s | explode | implode', '.arr | sort', '.obj', '.obj | keys', '.obj | to_entries',
  'empty', 'null', '.nul', '.t', '.missing', '[.[] | numbers] | add', '.n * 1e308', '9007199254740993',
  '[limit(3; range(10))]', '1.10', '[1.000, 1.5e3, 1E2]', '1.000 | tojson', '{a: 1.000} | tojson', '100000000000000000001',
  '100000000000000000001 | tostring', '.big | tojson', '1.000 == 1', '[1.000, 1] | unique', '0.1 | tostring',
  '"\\(1.10)"', '1e17 | tostring', '123456789012 | tostring', '.f * 3 | tostring', '[.big] | tojson | fromjson',
  '"12345678901234567890" | tonumber', '"1.000" | tonumber | tostring', '-1.5e-10 | tostring', '3 / 2 | tostring', '{"x": .int}', '.n | floor', '.small | tostring', '0.1 + 0.2', '1 / 3',
  '"\\u0000x"', '[splits(", ")]?', 'error("boom")', '.n | @text', '.arr | @csv', '-0', '-0 | tostring',
];
const enc = (v) => JSON.stringify(v, (k, x) => (typeof x === 'number' && !Number.isFinite(x) ? `#${x}` : Object.is(x, -0) ? '#-0' : x === undefined ? '#undefined' : x)) ?? '#undefined';
async function results(lib) {
  const jq = require(lib);
  const out = {};
  for (const f of FILTERS) {
    const r = {};
    try { r.sync = enc(jq.exec(input, f, { throwOnError: true })); } catch (e) { r.sync = `ERR ${e.message}`; }
    try { r.async = enc(await jq.execAsync(input, f, { throwOnError: true })); } catch (e) { r.async = `ERR ${e.message}`; }
    try { r.tpl = enc(jq.renderRecursively(input, { v: `{{${f}}}`, s: `x{{${f}}}y` })); } catch (e) { r.tpl = `ERR ${e.message}`; }
    try { r.tplAsync = enc(await jq.renderRecursivelyAsync(input, { v: `{{${f}}}`, s: `x{{${f}}}y` })); } catch (e) { r.tplAsync = `ERR ${e.message}`; }
    out[f] = r;
  }
  return out;
}
(async () => {
  const { execFileSync } = require('child_process');
  if (process.argv[4] === '--child') { process.stdout.write(JSON.stringify(await results(libA))); return; }
  const run = (lib) => JSON.parse(execFileSync(process.execPath, [__filename, lib, '', '--child'], { encoding: 'utf8' }));
  const a = run(libA), b = run(libB);
  let diffs = 0;
  for (const f of FILTERS) for (const k of ['sync', 'async', 'tpl', 'tplAsync']) {
    if (a[f][k] !== b[f][k]) { diffs++; console.log(`${f.padEnd(40)} ${k.padEnd(8)} A=${a[f][k]}  B=${b[f][k]}`); }
  }
  console.log(`${FILTERS.length} filters x 4 paths, ${diffs} differences`);
})();
