// Batches whose filters return parts of the shared input, so pooled programs would hold references
// into it. Programs go back to the pool and start again, or are evicted and freed, on other threads
// while the batch still uses the input. Every result is checked. Run in a child process: a double
// free or use-after-free aborts it.
const jq = require('../../lib');

jq.setCacheSize(8);

const BATCHES = 2000;
const FILTERS = 12;
// Each filter returns a sub-tree of the input, which shares memory with it in jq. The ", ." leaves a
// backtrack point holding the input after the first result, as filters with more outputs do.
const filters = Array.from({ length: FILTERS }, (_, k) => `(.items[${k}] | {id, tags, nested: .nested.deep}), .`);

const makeInput = (b) => ({
  items: Array.from({ length: FILTERS }, (_, k) => ({ id: `${b}-${k}`, tags: [b, k], nested: { deep: { v: b * k } } })),
});

(async () => {
  let next = 0, ok = 0, wrong = 0;
  const worker = async () => {
    while (next < BATCHES) {
      const b = next++;
      // Rotate the filter order so different batches hit different programs at the same time.
      const shift = b % FILTERS;
      const order = filters.map((_, k) => (k + shift) % FILTERS);
      const results = await jq.execAsyncMany(makeInput(b), order.map((k) => filters[k]));
      const good = results.every((r, j) => {
        const k = order[j];
        return r && r.id === `${b}-${k}` && r.tags[0] === b && r.tags[1] === k && r.nested.v === b * k;
      });
      good ? ok++ : wrong++;
    }
  };
  await Promise.all(Array.from({ length: 16 }, worker));
  const { evictions } = jq.getStats();
  process.stdout.write(JSON.stringify({ ok, wrong, evicted: evictions > 0 }));
})();
