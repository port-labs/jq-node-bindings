const jq = require('../lib');

describe('jq - compile error cache and stats', () => {
  it('answers a filter that failed to compile from the cache, with the same error', async () => {
    const bad = '.a | ] stats-test';
    const before = jq.getStats();
    let syncErr, asyncErr;
    try { jq.exec({}, bad, { throwOnError: true }); } catch (e) { syncErr = e; }
    try { await jq.execAsync({}, bad, { throwOnError: true }); } catch (e) { asyncErr = e; }
    const after = jq.getStats();

    expect(syncErr).toBeInstanceOf(jq.JqExecCompileError);
    expect(asyncErr).toBeInstanceOf(jq.JqExecCompileError);
    expect(asyncErr.message).toBe(syncErr.message);
    expect(after.compileErrors - before.compileErrors).toBe(1);
    expect(after.errorHits - before.errorHits).toBe(1);
  });

  it('reuses idle programs', async () => {
    const before = jq.getStats();
    for (let i = 0; i < 5; i++) expect(await jq.execAsync({ a: i }, '.a + 1 | . * 2')).toBe((i + 1) * 2);
    const after = jq.getStats();
    expect(after.compiles - before.compiles).toBe(1);
    expect(after.hits - before.hits).toBe(4);
    expect(after.programs).toBeLessThanOrEqual(after.budget);
  });

  it('keeps cached compile errors within the budget', () => {
    jq.setCacheSize(10);
    try {
      for (let i = 0; i < 50; i++) expect(jq.exec({}, `.a | ] budget-test-${i}`)).toBe(null);
      const stats = jq.getStats();
      expect(stats.programs).toBeLessThanOrEqual(stats.budget);
    } finally {
      jq.setCacheSize(1000);
    }
  });
});
