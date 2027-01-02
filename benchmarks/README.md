# Axon Benchmarks

Scaled compute and data-structure benchmarks modeled on [`examples/`](../examples/),
comparing Axon (`xo build` AOT and `xo run` warm JIT) against C (`clang -O2/-O3`,
`gcc -O2/-O3`), Rust (`rustc -O`), Go (`go build`), JavaScript (`bun`, `node`),
and Python (`python3`).

Existing files under `examples/` remain small and untouched so golden and CLI
tests stay fast and deterministic.

## Running

```sh
make bench                 # build Axon and run the full benchmark suite
make bench-check           # build all targets and verify stdout parity only
just bench --bench fib     # forward flags directly to benchmarks/run.py
```

Direct invocation:

```sh
python3 benchmarks/run.py                                 # all benchmarks & available toolchains
python3 benchmarks/run.py --bench fib,sieve               # subset of benchmarks
python3 benchmarks/run.py --impl axon-aot,clang-o2,gcc-o2   # subset of implementations
python3 benchmarks/run.py --json build/benchmarks/out.json
python3 benchmarks/run.py --check-only                    # fast build + stdout parity check
```

## Methodology

- **Exact output parity:** Before timing any benchmark, every implementation runs
  once and must exit `0` with byte-for-byte identical stdout to `axon-aot`.
- **Same algorithm, idiomatic code:** Each language implements the same algorithm
  as the corresponding `examples/*.xo` file using 64-bit signed integers
  (keeping intermediate values within IEEE-754 safe-integer range `< 2^53` so JS
  `Number` stays exact without `BigInt`). `sort` is the exception: it compares the
  sorts that the languages come with, whatever their algorithms (`qsort`, Rust's
  `sort`, `slices.Sort`, `Float64Array.prototype.sort`, `sorted`).
- **Isolated artifacts & cache:** Compiled binaries and the warm `axon-run` object
  cache live under `build/benchmarks/` (gitignored). `axon-aot` builds with
  `--no-cache` so reported compile time reflects a cold build.
- **Timing & telemetry:** Uses `hyperfine --shell=none` when available (avoiding
  shell startup overhead and capturing peak RSS plus hardware counters on
  hyperfine 2.x), falling back to Python's `time.perf_counter_ns()`.
- **C compiler:** `CC`, which `make` sets, links `axon-aot` and stands in for the `clang` or
  `gcc` that it is one of. So `CC=clang-23` builds `clang-o2` and `clang-o3`.
- **Baselines:** Each table reports ratios relative to both `axon-aot` and
  `clang-o2` (since Axon lowers to LLVM `default<O2>`).

## Benchmarks

| Name | Modeled on | Workload |
| --- | --- | --- |
| `fib` | `examples/fib.xo` | Naive doubly-recursive `fib(36)` |
| `fib_iter` | `examples/fib_iter.xo` | 1,000,000 data-dependent iterative `fib_iter(40..75)` rounds |
| `sieve` | `examples/sieve.xo` | Sieve of Eratosthenes up to 5,000,000, collecting primes and summing them |
| `quicksort` | `examples/quicksort.xo` | In-place Lomuto quicksort of 200,000 MINSTD pseudo-random integers |
| `radix` | `examples/radix/` | LSD radix sort of 200,000 31-bit integers, 11 times |
| `sort` | `list.sort` | The sort each language comes with, on 1,000,000 integers of 52 bits, 6 times |
| `maps` | `examples/maps.xo` | 100,000 integer map inserts, overwrites, lookups, and removals |

## Web servers

```sh
make bench-http                                             # all servers, about a minute
python3 benchmarks/run_http.py --server axon,rust,go          # some of them
python3 benchmarks/run_http.py --connections 1000 --rounds 5
python3 benchmarks/run_http.py --check-only                 # build, and compare the answers
taskset -c 8-15,24-31 python3 benchmarks/run_http.py        # only on these processors
```

`run_http.py` compares `http.serve` with axum (Rust), `net/http` (Go), `Bun.serve`, and
`node:http`. Each server in `http/` answers `GET /hello` with `{"hello":"world"}` as JSON and
all else with 404, written as one would in that language. Linux only.

- **Load:** `http/load.c` keeps 96 connections open, and each asks again as soon as it has its
  answer. So the times in the table are those of a server that has all it can do. A wrong
  answer ends the benchmark.
- **Cores:** the server gets a quarter of the processor cores (`--server-cores`) and the load
  tool the others. Both run on the same computer, so the network has no part in this. Whatever
  else runs on these cores lowers the numbers: `taskset` picks quiet ones.
- **Rounds:** each round goes through all servers, and the median of a server's rounds counts.
- **Compilers:** Axon builds for the processor at hand, so C and Rust do that here, too. C is
  built with `CC`, or else `clang` or `gcc`.
- **Processes:** Bun and Node answer with one process, on about one processor. Several of them
  would get more done.
- **`c`** is no real server, as it knows only two answers. It shows how much of the time the
  system itself takes.

The first build of the Rust server needs the internet for its packages.

## Adding a benchmark

Create `benchmarks/<name>/` containing `<name>.xo`, `<name>.c`, `<name>.rs`,
`<name>.go`, `<name>.js`, and `<name>.py`. `benchmarks/run.py` discovers new
directories automatically when `<name>.xo` is present. (`http/` has none, as servers
have a runner of their own.)
