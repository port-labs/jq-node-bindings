const { spawnSync } = require('child_process');
const path = require('path');
const jq = require('../lib');

const input = { name: 'svc', tags: ['a', 'b'], meta: { owner: 'team-x', score: 7 }, big: 12345678901234567890 };
const filters = [
  '.name',
  '.meta',
  '.tags | map(ascii_upcase)',
  '.meta.score * 2',
  '.big',
  'empty',
  '.missing',
  '.name | test("^s")',
  '.a | ] broken',
  'error("boom")',
  '.name | tonumber',
];

describe('jq - execAsyncMany', () => {
  it('returns what execAsync returns for each filter', async () => {
    const expected = await Promise.all(filters.map((filter) => jq.execAsync(input, filter)));
    expect(await jq.execAsyncMany(input, filters)).toEqual(expected);
    // Results are values, errors are null, no output is undefined.
    expect(expected.slice(0, 7)).toEqual(['svc', { owner: 'team-x', score: 7 }, ['A', 'B'], 14, 12345678901234567890, undefined, null]);
    expect(expected.slice(8)).toEqual([null, null, null]);
  });

  it('matches execAsync with enableEnv', async () => {
    const envFilters = ['env | type', '$ENV | type'];
    const expected = await Promise.all(envFilters.map((filter) => jq.execAsync({}, filter, { enableEnv: true })));
    expect(await jq.execAsyncMany({}, envFilters, { enableEnv: true })).toEqual(expected);
  });

  it('throws the first failing filter\'s error with throwOnError', async () => {
    await expect(jq.execAsyncMany(input, ['.name', '.a | ] broken', 'error("boom")'], { throwOnError: true }))
      .rejects.toBeInstanceOf(jq.JqExecCompileError);
    await expect(jq.execAsyncMany(input, ['.name', 'error("boom")'], { throwOnError: true }))
      .rejects.toThrow('jq: error: boom');
    await expect(jq.execAsyncMany(input, ['.name', '.meta.score'], { throwOnError: true })).resolves.toEqual(['svc', 7]);
  });

  it('fails every filter when the input can\'t be serialized', async () => {
    const cyclic = {};
    cyclic.self = cyclic;
    expect(await jq.execAsyncMany(cyclic, ['.a', '.b'])).toEqual([null, null]);
    await expect(jq.execAsyncMany(cyclic, ['.a'], { throwOnError: true })).rejects.toBeInstanceOf(jq.JqExecError);
  });

  it('stringifies the input once for the whole list', async () => {
    let stringified = 0;
    const counted = { toJSON() { stringified++; return { a: 1 }; } };
    expect(await jq.execAsyncMany(counted, ['.a', '.a + 1', '.a * 3'])).toEqual([1, 2, 3]);
    expect(stringified).toBe(1);
  });

  it('applies the timeout to each filter', async () => {
    const slow = 'reduce range(0; 1000000000) as $i (0; . + 1)';
    const results = await jq.execAsyncMany({ a: 1 }, ['.a', slow, '.a + 1'], { timeoutSec: 1 });
    expect(results).toEqual([1, null, 2]);
  }, 30000);

  it('handles an empty list and rejects filters that aren\'t strings', async () => {
    expect(await jq.execAsyncMany(input, [])).toEqual([]);
    await expect(jq.execAsyncMany(input, '.name')).rejects.toBeInstanceOf(TypeError);
    await expect(jq.execAsyncMany(input, ['.name', 3])).rejects.toBeInstanceOf(TypeError);
  });

  it('shares one input between pooled programs across threads without wrong results or crashes', () => {
    const fixture = path.join(__dirname, 'fixtures', 'exec-async-many.js');
    for (let i = 0; i < 5; i++) {
      const { status, signal, stdout, stderr } = spawnSync(process.execPath, [fixture], {
        env: { ...process.env, JQ_NODE_BINDINGS_THREADS: '4' },
        encoding: 'utf8',
        timeout: 60000,
      });
      expect({ status, signal, stdout, stderr: stderr.slice(0, 200) }).toEqual({
        status: 0,
        signal: null,
        stdout: JSON.stringify({ ok: 2000, wrong: 0, evicted: true }),
        stderr: '',
      });
    }
  }, 300000);
});
