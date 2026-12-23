const { spawnSync } = require('child_process');
const path = require('path');

const fixture = path.join(__dirname, 'fixtures', 'concurrent-invalid-input.js');

const run = (mode) =>
  spawnSync(process.execPath, [fixture, mode], {
    env: { ...process.env, JQ_NODE_BINDINGS_THREADS: '8' },
    encoding: 'utf8',
    timeout: 60000,
  });

describe('jq - concurrent calls with invalid input', () => {
  it.each(['async', 'sync'])('keeps one filter safe when %s calls get invalid input', (mode) => {
    const { status, signal, stdout, stderr } = run(mode);

    expect({ status, signal, stderr }).toEqual({ status: 0, signal: null, stderr: '' });
    const expected = mode === 'async' ? { ok: 50 * 12, invalid: 50 * 4 } : { ok: 50 * 16, invalid: 50 };
    expect(JSON.parse(stdout)).toEqual({ ...expected, wrong: 0, other: 0 });
  }, 70000);
});
