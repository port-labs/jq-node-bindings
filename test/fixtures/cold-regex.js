// Fresh process: the first regex compiles happen on several threadpool threads at once.
// Run in a child process: a heap corruption aborts it.
const jq = require('../../lib');

// [filter, expected result for `entity`]
const regexFilters = [
  ['.name | test("^svc-[0-9]+$")', true],
  ['.name | test("PROD"; "i")', false],
  ['[.tags[] | select(test("^team:"))] | length', 1],
  ['.name | capture("(?<p>[a-z]+)-(?<n>[0-9]+)") | .n', '1'],
  ['.name | sub("-"; "_")', 'svc_1'],
  ['.name | gsub("[0-9]"; "#")', 'svc-#'],
  ['.desc | [splits(", *")] | length', 3],
  ['.name | match("[0-9]+").string', '1'],
  ['[.tags[] | scan("[a-z]+")] | length', 3],
];
// Distinct filter strings, so every call compiles its own program and regexes.
const calls = [];
for (const [f, expected] of regexFilters) {
  for (let v = 0; v < 20; v++) calls.push({ filter: `(${f}) as $r | [$r, ${v}] | .[0]`, expected });
}

const entity = { name: 'svc-1', desc: 'a, b,c', tags: ['team:core', 'tier:1'] };

(async () => {
  let next = 0, ok = 0, wrong = 0, errors = 0;
  const worker = async () => {
    while (next < calls.length) {
      const { filter, expected } = calls[next++];
      try {
        const value = await jq.execAsync(entity, filter, { throwOnError: true });
        value === expected ? ok++ : wrong++;
      } catch {
        errors++;
      }
    }
  };
  await Promise.all(Array.from({ length: 20 }, worker));
  process.stdout.write(JSON.stringify({ ok, wrong, errors }));
})();
