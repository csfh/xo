# xo Benchmarks

Scaled compute and data-structure benchmarks modeled on [`examples/`](../examples/),
comparing `xo` (`xo build` AOT and `xo run` warm JIT) against C (`clang -O2/-O3`,
`gcc -O2/-O3`), Rust (`rustc -O`), Go (`go build`), JavaScript (`bun`, `node`),
and Python (`python3`).

Existing files under `examples/` remain small and untouched so golden and CLI
tests stay fast and deterministic.

## Running

```sh
make bench                 # build xo and run the full benchmark suite
make bench-check           # build all targets and verify stdout parity only
just bench --bench fib     # forward flags directly to benchmarks/run.py
```

Direct invocation:

```sh
python3 benchmarks/run.py                                 # all benchmarks & available toolchains
python3 benchmarks/run.py --bench fib,sieve               # subset of benchmarks
python3 benchmarks/run.py --impl xo-aot,clang-o2,gcc-o2   # subset of implementations
python3 benchmarks/run.py --json build/benchmarks/out.json
python3 benchmarks/run.py --check-only                    # fast build + stdout parity check
```

## Methodology

- **Exact output parity:** Before timing any benchmark, every implementation runs
  once and must exit `0` with byte-for-byte identical stdout to `xo-aot`.
- **Same algorithm, idiomatic code:** Each language implements the same algorithm
  as the corresponding `examples/*.xo` file using 64-bit signed integers
  (keeping intermediate values within IEEE-754 safe-integer range `< 2^53` so JS
  `Number` stays exact without `BigInt`).
- **Isolated artifacts & cache:** Compiled binaries and the warm `xo-run` object
  cache live under `build/benchmarks/` (gitignored). `xo-aot` builds with
  `--no-cache` so reported compile time reflects a cold build.
- **Timing & telemetry:** Uses `hyperfine --shell=none` when available (avoiding
  shell startup overhead and capturing peak RSS plus hardware counters on
  hyperfine 2.x), falling back to Python's `time.perf_counter_ns()`.
- **Baselines:** Each table reports ratios relative to both `xo-aot` and
  `clang-o2` (since `xo` lowers to LLVM `default<O2>`).

## Benchmarks

| Name | Modeled on | Workload |
| --- | --- | --- |
| `fib` | `examples/fib.xo` | Naive doubly-recursive `fib(36)` |
| `fib_iter` | `examples/fib_iter.xo` | 1,000,000 data-dependent iterative `fib_iter(40..75)` rounds |
| `sieve` | `examples/sieve.xo` | Sieve of Eratosthenes up to 5,000,000, collecting primes and summing them |
| `quicksort` | `examples/quicksort.xo` | In-place Lomuto quicksort of 200,000 MINSTD pseudo-random integers |
| `maps` | `examples/maps.xo` | 100,000 integer map inserts, overwrites, lookups, and removals |

## Adding a benchmark

Create `benchmarks/<name>/` containing `<name>.xo`, `<name>.c`, `<name>.rs`,
`<name>.go`, `<name>.js`, and `<name>.py`. `benchmarks/run.py` discovers new
directories automatically when `<name>.xo` is present.
