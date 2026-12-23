const { spawnSync } = require('child_process');
const path = require('path');

const fixture = path.join(__dirname, 'fixtures', 'pool-eviction.js');

describe('jq - program pool', () => {
  it('evicts programs while others are in use without wrong results or crashes', () => {
    for (let i = 0; i < 5; i++) {
      const { status, signal, stdout, stderr } = spawnSync(process.execPath, [fixture], {
        env: { ...process.env, JQ_NODE_BINDINGS_THREADS: '4' },
        encoding: 'utf8',
        timeout: 60000,
      });
      expect({ status, signal, stdout, stderr: stderr.slice(0, 200) }).toEqual({
        status: 0,
        signal: null,
        stdout: JSON.stringify({ ok: 3300, wrong: 0, errors: 0, evicted: true }),
        stderr: '',
      });
    }
  }, 300000);
});
