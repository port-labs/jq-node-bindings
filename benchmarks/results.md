# Benchmark results

All numbers are measured with `node benchmarks/bench.js --runs 3` (median of 3 fresh processes per
scenario) on an Apple Silicon Mac, Node 22.17, `JQ_NODE_BINDINGS_THREADS` / `UV_THREADPOOL_SIZE` = 4.
Raw runs are in `runs/`. Scenarios are described at the top of `bench.js`.

## Baseline (038c4ab) vs final (this branch)

From `runs/7-final-baseline.json` and `runs/7-final.json`, run back to back.

| Scenario | ops/s before | ops/s after | x | p99 before | p99 after | main thread ms before | after |
|---|---:|---:|---:|---:|---:|---:|---:|
| hot-small (calc-property shape) | 16,934 | 127,684 | 7.5 | 2.68 ms | 0.35 ms | 422 | 156 |
| hot-large (2000-item entity) | 596 | 1,928 | 3.2 | 58.0 ms | 15.8 ms | 1105 | 429 |
| one-filter | 30,782 | 252,142 | 8.2 | 1.28 ms | 0.19 ms | 473 | 79 |
| many-filters (2000 filters, cache 1000) | 3,333 | 6,793 | 2.0 | 13.0 ms | 5.0 ms | 480 | 343 |
| bad-filters (2 of 10 don't compile) | 19,424 | 147,009 | 7.6 | 2.23 ms | 0.36 ms | 518 | 135 |
| template-async (30 expressions) | 352 | 1,074 | 3.1 | 67.8 ms | 22.3 ms | 669 | 175 |
| io-under-load: jq calls | 609 | 1,670 | 2.7 | 51.3 ms | 27.3 ms | 1119 | 590 |
| io-under-load: file reads p99 | | | | 142.9 ms | 13.1 ms | | |
| sync-small | 12,801 | 39,134 | 3.1 | 0.45 ms | 0.13 ms | | |
| sync-large | 177 | 518 | 2.9 | 12.0 ms | 4.1 ms | | |

Peak RSS is unchanged within 1 to 6 MB in every scenario.

Linux (`jq-lock-repro` Docker image, arm64, same script), before vs after: hot-small 19.3k to 133k,
hot-large 822 to 1,867, template-async 467 to 1,040, sync-large 203 to 398, file-read p99 under jq
load 94 ms to 16.7 ms.

## Per item

ops/s after each commit, cumulative (`runs/0..6`). bad-filters and io-under-load were added with the
items that target them, so they start later.

| Scenario | 0 baseline | 1 pool | 2 strings | 3 error cache | 4 threads | 5 decNumber off | 6 -O2 |
|---|---:|---:|---:|---:|---:|---:|---:|
| hot-small | 16,748 | 41,210 | 42,156 | 39,224 | 41,607 | 42,131 | 121,282 |
| hot-large | 659 | 636 | 628 | 651 | 612 | 686 | 1,995 |
| one-filter | 30,160 | 97,331 | 96,493 | 95,984 | 91,088 | 94,581 | 265,350 |
| many-filters | 3,465 | 3,290 | 3,493 | 3,488 | 3,352 | 3,490 | 7,208 |
| bad-filters | 19,424 * | | | 52,535 | 51,381 | 55,036 | 154,445 |
| template-async | 384 | 318 | 376 | 378 | 362 | 379 | 1,070 |
| sync-small | 12,938 | 12,452 | 12,722 | 12,707 | 12,788 | 13,459 | 43,029 |
| sync-large | 175 | 181 | 177 | 181 | 184 | 187 | 544 |

\* from `runs/7-final-baseline.json`; the scenario was added later.

Main-thread busy ms (what the event loop pays per scenario):

| Scenario | 0 | 1 pool | 2 strings | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|---:|
| hot-large | 965 | 1035 | 521 | 416 | 449 | 382 | 361 |
| template-async | 519 | 821 | 257 | 220 | 256 | 246 | 175 |
| one-filter | 469 | 202 | 182 | 184 | 186 | 158 | 75 |

What each item bought:

1. **Pool of programs per filter.** Concurrent calls on one filter no longer queue on one program's
   mutex: hot-small 2.5x, one-filter 3.2x. No change for large inputs (parse-bound) or many-filters
   (compile-bound).
2. **Strings.** Async results come back as JSON text and `JSON.parse` builds the value; templates
   stringify the input once per render. Throughput is flat, but main-thread time halves on hot-large
   (1035 to 521 ms) and drops 3x on template-async (821 to 257 ms). That is the event loop time
   port-api gets back.
3. **Compile-error cache, `getStats()`.** bad-filters 20k to 52k ops/s: a broken user filter is no
   longer recompiled on every call.
4. **Own jq threads.** Throughput flat; file reads under jq load: p99 126 ms to 1.6 ms (`runs/4`).
   jq no longer blocks fs, dns.lookup, zlib and crypto on libuv's pool.
5. **decNumber off.** +9% on hot filters, +3 to 5% elsewhere (at -O2). Changes output, see below.
6. **-O2.** The build passed CFLAGS without `-O`, so jq and oniguruma were compiled at -O0. jq's
   parser goes from 33 MB/s to 105 MB/s. 2.9 to 3.4x on every scenario.

## Behaviour changes

- `setCacheSize(n)` counts compiled programs, not filters. One hot filter can hold up to
  threads + 1 programs.
- `JQ_NODE_BINDINGS_THREADS` (default 4) sets the jq thread count. `UV_THREADPOOL_SIZE` no longer
  affects jq.
- Async: a string containing a NUL byte is returned whole (it was cut at the NUL). NaN and
  Infinity results are unchanged.
- decNumber off (`runs/5-decnum-off-diff.txt`, 48 differences over 75 filters x 4 paths): literals
  print canonically (`1.000` to `1`), large literals print as `1e+20`, exponents as `1e-07` instead of
  `1E-7` (also for input values in `tostring` and string interpolation), `12345678901234567890 ==
  12345678901234567890` compares as doubles, and `1e1000` in async gives `1.797e308` instead of
  Infinity.
- Without decNumber, the oniguruma init race is much harder to hit: with `onig_initialize`
  removed, `test/cold-regex.test.js`'s fixture crashed 1 to 4 of 300 Linux processes before the
  decNumber commit and 0 of 300 after it. The init stays; the test just catches its removal far
  less often while decNumber is off.

## Tried and dropped

| Idea | Result | Why dropped |
|---|---|---|
| Sync result as JSON text | sync-small 12,741 vs 12,722 ops/s, sync-large 170 vs 177 | No gain, and it changes NaN/Infinity |
| Memoize `formatFilter` | ~106 ns per call, under 0.5% | Not worth the code |
| Sync jv to napi rewrite (`napi_set_element`, sized strings) | 187 vs 189 ops/s | No gain |
| Bigger default cache | a compile costs ~0.88 ms vs ~2.5 µs per cached call, but a program holds 3.5 to 33 KB | Tune per service with `getStats()` instead |

## How to try it

```sh
cd ~/Documents/Projects/jq-node-bindings-opt && npm ci && npx jest
node benchmarks/bench.js --runs 3                                   # this branch
JQ_LIB=/path/to/other/checkout/lib node benchmarks/bench.js --runs 3  # any other build
node benchmarks/behaviour-diff.js /path/to/other/lib ./lib          # output differences
```
