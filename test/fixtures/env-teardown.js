// Tears an environment down while its execAsync calls still run on jq threads: a Worker is
// terminated, or the process exits. Run in a child process: a use-after-free aborts it.
const { Worker, isMainThread, parentPort } = require('worker_threads');
const jq = require('../../lib');

const slow = '[range(0; 2000000)] | length';
const startSlowCalls = () => {
  for (let i = 0; i < 16; i++) jq.execAsync({}, slow);
};

if (!isMainThread) {
  startSlowCalls();
  parentPort.postMessage('started');
} else if (process.argv[2] === 'exit') {
  startSlowCalls();
  setTimeout(() => process.exit(0), 50);
} else {
  (async () => {
    for (let i = 0; i < 5; i++) {
      const worker = new Worker(__filename);
      await new Promise((resolve) => worker.once('message', resolve));
      await new Promise((resolve) => setTimeout(resolve, 50));
      await worker.terminate();
    }
    // The jq threads finish the terminated Workers' calls, then serve this thread.
    const result = await jq.execAsync({ a: 1 }, '.a + 1');
    process.stdout.write(JSON.stringify({ result }));
  })();
}
