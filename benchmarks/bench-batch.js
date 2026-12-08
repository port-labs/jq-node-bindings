// Calculation properties per entity: entities per second for K filters per entity, 16 entities in flight.
// Usage: JQ_LIB=<path to lib> node benchmarks/bench-batch.js <K> <items per entity>
// seq: port-api today (await execAsync per property). all: Promise.all of execAsync. many: execAsyncMany.
const jq = require(process.env.JQ_LIB || require('path').join(__dirname, '..', 'lib'));
const K = Number(process.argv[2] || 10);
const SIZE = Number(process.argv[3] || 50); // items in the entity
const entity = (i) => ({
  identifier: `svc-${i}`, title: `Service ${i}`, blueprint: 'service',
  properties: { language: 'go', tier: i % 3, owners: ['a', 'b'], url: 'https://x.io/' + i,
    items: Array.from({ length: SIZE }, (_, k) => ({ id: k, name: `item-${k}`, score: k * 1.5, tags: ['x', 'y', 'z'] })) },
  relations: { team: 'team-' + (i % 7), domain: 'payments' },
});
const filters = Array.from({ length: K }, (_, k) => [
  `.properties.tier + ${k}`, `.title | ascii_downcase`, `.properties.items | map(.score) | add`,
  `.properties.items | length`, `.relations.team + "-${k}"`, `.properties.url | test("x")`,
][k % 6]);
const modes = {
  seq: async (e) => { const r = []; for (const f of filters) r.push(await jq.execAsync(e, f)); return r; },
  all: (e) => Promise.all(filters.map((f) => jq.execAsync(e, f))),
  many: (e) => jq.execAsyncMany(e, filters),
};
if (!jq.execAsyncMany) delete modes.many; // main has no batch API
const run = async (mode, ms) => {
  let n = 0; const end = Date.now() + ms;
  await Promise.all(Array.from({ length: 16 }, async () => { while (Date.now() < end) { await modes[mode](entity(n)); n++; } }));
  return Math.round(n / (ms / 1000));
};
(async () => {
  const check = await Promise.all(Object.keys(modes).map((m) => modes[m](entity(1))));
  if (new Set(check.map((c) => JSON.stringify(c))).size !== 1) throw new Error('results differ');
  for (const m of Object.keys(modes)) await run(m, 500); // warm up
  const out = { K, SIZE };
  for (let round = 0; round < 5; round++) for (const m of Object.keys(modes)) (out[m] ||= []).push(await run(m, 2000));
  for (const m of Object.keys(modes)) out[m] = out[m].sort((a, b) => a - b)[2]; // median of 5
  console.log(JSON.stringify(out));
})();
