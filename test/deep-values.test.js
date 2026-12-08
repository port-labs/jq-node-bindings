const { spawnSync } = require('child_process');
const path = require('path');

const lib = path.join(__dirname, '..', 'lib');

describe('jq - deeply nested values', () => {
  // jq recurses on nested values. A filter that builds a deep value must not overflow a jq
  // thread's stack and crash the process. Run in a child process: an overflow kills it.
  it('handles a 50,000-deep value in execAsync', () => {
    const script = `require(${JSON.stringify(lib)})
      .execAsync({}, 'reduce range(0; 50000) as $i (0; [.]) | 1', { throwOnError: true })
      .then((v) => process.stdout.write(String(v)), (e) => process.stdout.write('error: ' + e.message));`;
    const { status, signal, stdout } = spawnSync(process.execPath, ['-e', script], { encoding: 'utf8', timeout: 60000 });
    expect({ status, signal, stdout }).toEqual({ status: 0, signal: null, stdout: '1' });
  }, 60000);
});
