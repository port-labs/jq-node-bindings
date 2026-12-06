const { spawnSync } = require('child_process');
const path = require('path');

const fixture = path.join(__dirname, 'fixtures', 'cold-regex.js');
// The race hits a few percent of fresh processes, so one process proves nothing.
const PROCESSES = 100;

describe('jq - first regex use in a fresh process', () => {
  it('survives concurrent first regex compiles', () => {
    const failures = [];
    for (let i = 0; i < PROCESSES; i++) {
      const { status, signal, stdout, stderr } = spawnSync(process.execPath, [fixture], {
        env: { ...process.env, JQ_NODE_BINDINGS_THREADS: '4' },
        encoding: 'utf8',
        timeout: 30000,
      });
      if (status !== 0 || stdout !== JSON.stringify({ ok: 180, wrong: 0, errors: 0 })) {
        failures.push({ status, signal, stdout, stderr: stderr.slice(0, 200) });
      }
    }

    expect(failures).toEqual([]);
  }, 300000);
});
