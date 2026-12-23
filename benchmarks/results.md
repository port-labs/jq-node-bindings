# Benchmark results

All numbers are measured with `node benchmarks/bench.js --runs 3` (median of 3 fresh processes per
scenario) on an Apple Silicon Mac, Node 22.17, `JQ_NODE_BINDINGS_THREADS` / `UV_THREADPOOL_SIZE` = 4.
Raw runs are in `runs/`. Scenarios are described at the top of `bench.js`.

## Baseline (038c4ab) vs final (this branch)

The branch ships with decNumber on (see "Tried and dropped"). Before: `runs/7-final-baseline.json`.
After: `runs/8-final-decnum-on.json`. The decNumber-off column (`runs/7-final.json`) shows what
dropping it would add.

| Scenario | ops/s before | ops/s after | x | p99 before | p99 after | main ms before | main ms after | ops/s decNumber off |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| hot-small (calc-property shape) | 16,934 | 96,315 | 5.7 | 2.68 ms | 0.68 ms | 422 | 203 | 127,684 |
| hot-large (2000-item entity) | 596 | 1,567 | 2.6 | 58.0 ms | 25.8 ms | 1105 | 508 | 1,928 |
| one-filter | 30,782 | 175,770 | 5.7 | 1.28 ms | 0.40 ms | 473 | 114 | 252,142 |
| many-filters (2000 filters, cache 1000) | 3,333 | 6,429 | 1.9 | 13.0 ms | 8.8 ms | 480 | 419 | 6,793 |
| bad-filters (2 of 10 don't compile) | 19,424 | 150,989 | 7.8 | 2.23 ms | 0.34 ms | 518 | 132 | 147,009 |
| template-async (30 expressions) | 352 | 971 | 2.8 | 67.8 ms | 25.1 ms | 669 | 216 | 1,074 |
| io-under-load: jq calls | 609 | 1,574 | 2.6 | 51.3 ms | 27.6 ms | 1119 | 622 | 1,670 |
| io-under-load: file reads p99 | | | | 142.9 ms | 10.5 ms | | | |
| sync-small | 12,801 | 37,511 | 2.9 | 0.45 ms | 0.14 ms | | | 39,134 |
| sync-large | 177 | 505 | 2.9 | 12.0 ms | 4.0 ms | | | 518 |

Run to run noise is 10 to 20% on the fastest scenarios: a 5-run rerun of the final build gave
hot-small 114,255, one-filter 192,012, template-async 982 ops/s.

Peak RSS is unchanged within 1 to 9 MB in every scenario.

Linux (`jq-lock-repro` Docker image, arm64, same script, decNumber off build), before vs after:
hot-small 19.3k to 133k, hot-large 822 to 1,867, template-async 467 to 1,040, sync-large 203 to 398,
file-read p99 under jq load 94 ms to 16.7 ms.

## main (13aec93) vs this branch, with execAsyncMany

Rerun on 2026-12-07, same machine and command, load average 9 to 12 from other work. main is built
from 038c4ab, which has the same code as main's 13aec93. Raw: `runs/9-main-13aec93.json`,
`runs/9-pr.json`, `runs/9-batch.txt`.

| Scenario | ops/s main | ops/s branch | x | p99 ms | main-thread ms | RSS MB |
|---|---:|---:|---:|---|---|---|
| hot-small | 15,223 | 118,820 | 7.8 | 4.28 -> 0.37 | 548 -> 167 | 55 -> 55 |
| hot-large | 599 | 1,777 | 3.0 | 51.3 -> 16.2 | 1136 -> 396 | 120 -> 116 |
| one-filter | 31,355 | 198,718 | 6.3 | 1.57 -> 0.29 | 477 -> 100 | 52 -> 54 |
| many-filters | 3,308 | 6,902 | 2.1 | 9.0 -> 4.1 | 534 -> 374 | 75 -> 72 |
| bad-filters | 20,294 | 121,474 | 6.0 | 1.96 -> 0.51 | 492 -> 163 | 55 -> 56 |
| template-async | 366 | 821 | 2.2 | 66.2 -> 35.2 | 678 -> 276 | 95 -> 88 |
| io-under-load | 571 | 1,718 | 3.0 | 61.9 -> 17.6 | 1271 -> 576 | 122 -> 127 |
| io-under-load: file reads p99 | | | | 138.9 -> 8.4 | | |
| sync-small | 12,091 | 36,245 | 3.0 | 0.48 -> 0.15 | | 50 -> 50 |
| sync-large | 171 | 479 | 2.8 | 11.4 -> 4.6 | | 106 -> 107 |

Calculation properties (`node benchmarks/bench-batch.js <K> <items>`): entities per second, K
filters per entity, 16 entities in flight, median of 5 two-second rounds. seq is what port-api does
today (one `await execAsync` per property); main has no execAsyncMany.

| K filters, entity items | main seq | branch seq | branch execAsyncMany | many vs main seq |
|---|---:|---:|---:|---:|
| 5, 10 | 14,956 | 34,858 | 100,958 | 6.8x |
| 5, 200 | 1,255 | 3,180 | 12,878 | 10.3x |
| 20, 10 | 3,708 | 8,194 | 37,362 | 10.1x |
| 20, 200 | 312 | 806 | 8,403 | 26.9x |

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
5. **decNumber off.** Dropped, see below.
6. **-O2.** The build passed CFLAGS without `-O`, so jq and oniguruma were compiled at -O0. jq's
   parser goes from 33 MB/s to 105 MB/s. 2.9 to 3.4x on every scenario.

## Behaviour changes

- `setCacheSize(n)` counts compiled programs, not filters. One hot filter can hold up to
  threads + 1 programs.
- `JQ_NODE_BINDINGS_THREADS` (default 4) sets the jq thread count. `UV_THREADPOOL_SIZE` no longer
  affects jq.
- Async: a string containing a NUL byte is returned whole (it was cut at the NUL). NaN and
  Infinity results are unchanged.
- None from decNumber: it was turned off in one commit and back on in the next. For the record,
  what turning it off would change (`runs/5-decnum-off-diff.txt`, 48 differences over 75 filters x 4 paths): literals
  print canonically (`1.000` to `1`), large literals print as `1e+20`, exponents as `1e-07` instead of
  `1E-7` (also for input values in `tostring` and string interpolation), `12345678901234567890 ==
  12345678901234567890` compares as doubles, and `1e1000` in async gives `1.797e308` instead of
  Infinity.

## cold-regex test sensitivity

With `onig_initialize` removed, the fixture in `test/cold-regex.test.js` crashed Linux processes
(heap errors) at these rates: 3 of 200 on 038c4ab; 9 of 1200 across the -O0 commits of this
branch; 3 of 1500 on the final build. So the race is still there and the init is still needed, but
the test's 100 processes catch a missing init about 1 time in 5 on this branch, against about 1 in
2 before. Faster code (-O2) likely shrinks the race window (guess).

## Tried and dropped

| Idea | Result | Why dropped |
|---|---|---|
| Sync result as JSON text | sync-small 12,741 vs 12,722 ops/s, sync-large 170 vs 177 | No gain, and it changes NaN/Infinity |
| Memoize `formatFilter` | ~106 ns per call, under 0.5% | Not worth the code |
| Sync jv to napi rewrite (`napi_set_element`, sized strings) | 187 vs 189 ops/s | No gain |
| decNumber off (`--disable-decnum`) | 3-run medians: +33% hot-small, +43% one-filter, +23% hot-large, +11% template-async, +2 to 6% elsewhere; 5 runs: +12% hot-small, +31% one-filter | Changes number output in 48 of 300 checks |
| Bigger default cache | a compile costs ~0.88 ms vs ~2.5 µs per cached call, but a program holds 3.5 to 33 KB | Tune per service with `getStats()` instead |

## How to try it

```sh
cd ~/Documents/Projects/jq-node-bindings-opt && npm ci && npx jest
node benchmarks/bench.js --runs 3                                   # this branch
JQ_LIB=/path/to/other/checkout/lib node benchmarks/bench.js --runs 3  # any other build
node benchmarks/behaviour-diff.js /path/to/other/lib ./lib          # output differences
```
