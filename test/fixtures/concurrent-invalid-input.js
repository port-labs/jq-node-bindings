// Runs one cached filter concurrently while some calls get input jq can't parse
// (a lone high surrogate). Run in a child process: a heap corruption aborts it.
const jq = require('../../lib');

const mode = process.argv[2]; // 'async' or 'sync'
const ROUNDS = 50;
const ITEMS = 200;
const filter = '[.items[]? | {id, name, t: (.tags | join(","))}] | length';
const valid = { items: Array.from({ length: ITEMS }, (_, i) => ({ id: i, name: 'n' + i, tags: ['x', 'y', 'z'] })) };
const invalid = { items: [{ id: 1, name: 'cut emoji \ud83d', tags: [] }] };

(async () => {
  const counts = { ok: 0, wrong: 0, invalid: 0, other: 0 };
  for (let round = 0; round < ROUNDS; round++) {
    const calls = [];
    for (let k = 0; k < 16; k++) {
      // 'sync' mode sends invalid input only through the sync call below.
      const input = mode === 'async' && k % 4 === 0 ? invalid : valid;
      calls.push(
        jq.execAsync(input, filter, { throwOnError: true }).then(
          (value) => (value === ITEMS ? counts.ok++ : counts.wrong++),
          (err) => (err.message === 'Invalid JSON input' ? counts.invalid++ : counts.other++),
        ),
      );
    }
    if (mode === 'sync') {
      try {
        jq.exec(invalid, filter, { throwOnError: true });
      } catch (err) {
        err.message === 'Invalid JSON input' ? counts.invalid++ : counts.other++;
      }
    }
    await Promise.all(calls);
  }
  process.stdout.write(JSON.stringify(counts));
})();
