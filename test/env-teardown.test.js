const { spawnSync } = require('child_process');
const path = require('path');

const fixture = path.join(__dirname, 'fixtures', 'env-teardown.js');
const run = (mode) =>
  spawnSync(process.execPath, [fixture, mode], {
    env: { ...process.env, JQ_NODE_BINDINGS_THREADS: '4' },
    encoding: 'utf8',
    timeout: 60000,
  });

describe('jq - environment teardown with calls in flight', () => {
  it('survives terminating Workers with execAsync calls running', () => {
    const { status, signal, stdout, stderr } = run('worker');
    expect({ status, signal, stdout, stderr }).toEqual({ status: 0, signal: null, stdout: '{"result":2}', stderr: '' });
  }, 70000);

  it('exits cleanly with execAsync calls running', () => {
    for (let i = 0; i < 5; i++) {
      const { status, signal, stderr } = run('exit');
      expect({ status, signal, stderr }).toEqual({ status: 0, signal: null, stderr: '' });
    }
  }, 70000);
});
