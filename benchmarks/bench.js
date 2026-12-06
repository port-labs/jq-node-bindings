// Benchmark for jq-node-bindings. Each scenario runs in a fresh child process so RSS is per scenario.
// Usage: node benchmarks/bench.js [--runs 3] [--only name,...] [--out file.json]
// Measures: throughput (calls/s), per-call latency p50/p99 (includes queueing), main-thread busy time
// (event loop utilization, active ms) and peak RSS.
const { spawnSync } = require('child_process');
const path = require('path');
const fs = require('fs');

const SCENARIOS = {
  // A few filters, hit concurrently: the calculation-property shape (same filter over many entities).
  'hot-small': { mode: 'async', filters: 'hot', entity: 'small', calls: 20000, concurrency: 20 },
  'hot-large': { mode: 'async', filters: 'hot', entity: 'large', calls: 1000, concurrency: 20 },
  // One filter only, so every call contends on the same cached program.
  'one-filter': { mode: 'async', filters: 'one', entity: 'small', calls: 20000, concurrency: 20 },
  // More distinct filters than the cache holds (1000), so compiles and evictions dominate.
  'many-filters': { mode: 'async', filters: 'many', entity: 'small', calls: 10000, concurrency: 20 },
  // A mapping where 2 of 10 expressions fail to compile (a broken user filter).
  'bad-filters': { mode: 'async', filters: 'with-bad', entity: 'small', calls: 20000, concurrency: 20 },
  // Mapping-style template render: 30 jq expressions per entity.
  'template-async': { mode: 'template', entity: 'medium', calls: 300, concurrency: 20 },
  // jq load plus file reads, which use libuv's threadpool: shows whether jq holds up other I/O.
  'io-under-load': { mode: 'io', filters: 'hot', entity: 'large', calls: 1000, concurrency: 20 },
  'sync-small': { mode: 'sync', filters: 'hot', entity: 'small', calls: 20000 },
  'sync-large': { mode: 'sync', filters: 'hot', entity: 'large', calls: 500 },
};

const HOT = [
  '.properties.name | test("^svc-[0-9]+$")',
  '.properties.tags | map(select(startswith("team:"))) | length',
  '{id: .identifier, n: .properties.name, t: (.properties.tags | join(","))}',
  '.properties.items | map(.value) | add',
  '.properties.name | ascii_upcase',
  '[.properties.items[] | select(.active)] | length',
  '.properties.desc | gsub("[aeiou]"; "*")',
  '.properties.items | map({k: .key, v: .value, l: .label})',
];

function entity(size, i = 0) {
  const n = { small: 5, medium: 100, large: 2000 }[size];
  return {
    identifier: `svc-${i}`,
    title: `Service ${i}`,
    properties: {
      name: `svc-${i}`,
      desc: 'a service that does things, owned by a team, deployed to production',
      tags: ['team:core', 'tier:1', 'lang:go', 'env:prod'],
      items: Array.from({ length: n }, (_, k) => ({ key: `k${k}`, value: k * 1.5, active: k % 3 === 0, label: `label-${k}-${i}` })),
    },
    relations: { owner: 'team-core' },
  };
}

function template() {
  const t = { identifier: '{{ .identifier }}', title: '{{ .title }}', properties: {} };
  for (let i = 0; i < 28; i++) t.properties[`p${i}`] = `{{ ${HOT[i % HOT.length]} }}`;
  return t;
}

function pct(sorted, p) {
  return sorted[Math.min(sorted.length - 1, Math.floor((p / 100) * sorted.length))];
}

async function runChild(name) {
  const s = SCENARIOS[name];
  const jq = require(process.env.JQ_LIB || path.join(__dirname, '..', 'lib'));
  const { performance } = require('perf_hooks');
  const filters = s.filters === 'one' ? [HOT[2]] : s.filters === 'with-bad' ? [...HOT, '.properties | ] broken', '.a | foo(1)']
    : s.filters === 'many'
    ? Array.from({ length: 2000 }, (_, i) => `${HOT[i % HOT.length]} | [., ${i}] | .[0]`)
    : HOT;
  const entities = Array.from({ length: 50 }, (_, i) => entity(s.entity, i));
  const tpl = s.mode === 'template' ? template() : null;
  const lat = new Float64Array(s.calls);
  let ioLat = null, readers = null, stopReaders = null;
  let errors = 0;

  // Warm-up outside the measured window for hot sets (compiles), not for many-filters.
  if (s.filters !== 'many' && s.mode !== 'sync') await Promise.all(filters.map((f) => jq.execAsync(entities[0], f).catch(() => {})));
  if (s.mode === 'sync') for (const f of filters) jq.exec(entities[0], f);

  const elu0 = performance.eventLoopUtilization();
  const t0 = performance.now();
  if (s.mode === 'sync') {
    for (let i = 0; i < s.calls; i++) {
      const a = performance.now();
      const r = jq.exec(entities[i % entities.length], filters[i % filters.length]);
      if (r === null) errors++;
      lat[i] = performance.now() - a;
    }
  } else {
    let next = 0;
    if (s.mode === 'io') {
      // Readers run while jq calls are in flight; their latency is the metric.
      const fsp = require('fs/promises');
      ioLat = [];
      let stop = false;
      const reader = async () => {
        while (!stop) {
          const a = performance.now();
          await fsp.readFile(__filename);
          ioLat.push(performance.now() - a);
        }
      };
      readers = Array.from({ length: 4 }, reader);
      stopReaders = () => { stop = true; return Promise.all(readers); };
    }
    const worker = async () => {
      while (next < s.calls) {
        const i = next++;
        const a = performance.now();
        try {
          const r = s.mode === 'template'
            ? await jq.renderRecursivelyAsync(entities[i % entities.length], tpl, { throwOnError: true })
            : await jq.execAsync(entities[i % entities.length], filters[i % filters.length], { throwOnError: true });
          if (r === null || r === undefined) errors++;
        } catch {
          errors++;
        }
        lat[i] = performance.now() - a;
      }
    };
    await Promise.all(Array.from({ length: s.concurrency }, worker));
    if (stopReaders) await stopReaders();
  }
  const wall = performance.now() - t0;
  const elu = performance.eventLoopUtilization(elu0);
  const sorted = Array.from(lat).sort((x, y) => x - y);
  const out = {
    name,
    calls: s.calls,
    errors,
    ops_s: Math.round((s.calls / wall) * 1000),
    p50_ms: +pct(sorted, 50).toFixed(3),
    p99_ms: +pct(sorted, 99).toFixed(3),
    main_busy_ms: Math.round(elu.active),
    wall_ms: Math.round(wall),
    rss_mb: Math.round(process.resourceUsage().maxRSS / 1024),
  };
  if (ioLat) {
    const io = ioLat.sort((x, y) => x - y);
    Object.assign(out, { io_reads: io.length, io_p50_ms: +pct(io, 50).toFixed(3), io_p99_ms: +pct(io, 99).toFixed(3) });
  }
  if (jq.getStats) out.stats = jq.getStats();
  process.stdout.write(JSON.stringify(out));
}

function median(xs) {
  const s = [...xs].sort((a, b) => a - b);
  return s[Math.floor(s.length / 2)];
}

function main() {
  const args = process.argv.slice(2);
  const get = (k, d) => (args.includes(k) ? args[args.indexOf(k) + 1] : d);
  const runs = Number(get('--runs', 3));
  const only = get('--only', null);
  const names = only ? only.split(',') : Object.keys(SCENARIOS);
  const results = {};
  for (const name of names) {
    const rows = [];
    for (let r = 0; r < runs; r++) {
      const c = spawnSync(process.execPath, [__filename, '--child', name], {
        env: { UV_THREADPOOL_SIZE: '4', ...process.env },
        encoding: 'utf8',
        timeout: 600000,
      });
      if (c.status !== 0) {
        console.error(`${name} run ${r} failed: status=${c.status} signal=${c.signal} ${c.stderr.slice(0, 300)}`);
        continue;
      }
      rows.push(JSON.parse(c.stdout));
    }
    if (!rows.length) continue;
    const m = { name, calls: rows[0].calls, runs: rows.length };
    for (const k of ['errors', 'ops_s', 'p50_ms', 'p99_ms', 'main_busy_ms', 'wall_ms', 'rss_mb', 'io_reads', 'io_p50_ms', 'io_p99_ms']) {
      if (rows[0][k] !== undefined) m[k] = median(rows.map((x) => x[k]));
    }
    if (rows[0].stats) m.stats = rows[rows.length - 1].stats;
    results[name] = m;
    console.log(`${name.padEnd(15)} ops/s=${String(m.ops_s).padStart(7)} p50=${m.p50_ms}ms p99=${m.p99_ms}ms main=${m.main_busy_ms}ms wall=${m.wall_ms}ms rss=${m.rss_mb}MB errors=${m.errors}${m.io_reads !== undefined ? ` io_reads=${m.io_reads} io_p50=${m.io_p50_ms}ms io_p99=${m.io_p99_ms}ms` : ''}`);
  }
  const out = get('--out', null);
  if (out) fs.writeFileSync(out, JSON.stringify(results, null, 2));
}

if (process.argv[2] === '--child') runChild(process.argv[3]).catch((e) => { console.error(e); process.exit(1); });
else main();
