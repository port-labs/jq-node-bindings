// Fresh process: the first regex compiles happen on several threadpool threads at once.
// Run in a child process: a heap corruption aborts it.
const jq = require('../../lib');

const regexFilters = [
  '.name | test("^svc-[0-9]+$")',
  '.name | test("PROD"; "i")',
  '[.tags[] | select(test("^team:"))] | length',
  '.name | capture("(?<p>[a-z]+)-(?<n>[0-9]+)") | .n',
  '.name | sub("-"; "_")',
  '.name | gsub("[0-9]"; "#")',
  '.desc | [splits(", *")] | length',
  '.name | match("[0-9]+").string',
  '[.tags[] | scan("[a-z]+")] | length',
];
// Distinct filter strings, so every call compiles its own program and regexes.
const filters = [];
for (const f of regexFilters) for (let v = 0; v < 20; v++) filters.push(`(${f}) as $r | [$r, ${v}] | .[0]`);

const entity = { name: 'svc-1', desc: 'a, b,c', tags: ['team:core', 'tier:1'] };

(async () => {
  let next = 0, ok = 0, errors = 0;
  const worker = async () => {
    while (next < filters.length) {
      const f = filters[next++];
      try {
        await jq.execAsync(entity, f, { throwOnError: true });
        ok++;
      } catch {
        errors++;
      }
    }
  };
  await Promise.all(Array.from({ length: 20 }, worker));
  process.stdout.write(JSON.stringify({ ok, errors }));
})();
