// A cache budget far below the number of filters, so programs are evicted while other programs of
// the same and other filters are in use. Every result is checked. Run in a child process: a
// use-after-free aborts it.
const jq = require('../../lib');

jq.setCacheSize(1); // clamped up to the threadpool size

const FILTERS = 50;
const CALLS = 3000;
const hot = '[range(0; 300)] | map(. * 2) | add';
const hotExpected = 89700;
const filterFor = (v) => `[range(0; 200)] | map(. + ${v}) | add`;
const expectedFor = (v) => 19900 + 200 * v;

(async () => {
  let next = 0, ok = 0, wrong = 0, errors = 0;
  const worker = async () => {
    while (next < CALLS) {
      const i = next++;
      const useHot = i % 3 === 0;
      const v = i % FILTERS;
      try {
        const value = await jq.execAsync({}, useHot ? hot : filterFor(v), { throwOnError: true });
        value === (useHot ? hotExpected : expectedFor(v)) ? ok++ : wrong++;
      } catch {
        errors++;
      }
      // The main thread takes programs from the same pool while async calls hold others.
      if (i % 10 === 0) jq.exec({}, filterFor(v)) === expectedFor(v) ? ok++ : wrong++;
    }
  };
  await Promise.all(Array.from({ length: 20 }, worker));
  process.stdout.write(JSON.stringify({ ok, wrong, errors }));
})();
