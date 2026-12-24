# xo

xo is a small programming language with a compiler written in C23 that uses
LLVM as its backend. The grammar has significant newlines and statements that
start with a sigil: `$`, `#`, and `~` bindings/assignments, `?` conditionals,
`*` loops, `|` matches, `&` effect blocks, and `+` / `-` to spawn and join
tasks. The full grammar is in [`NORTHSTAR.md`](NORTHSTAR.md#grammar).

The compiler is written in clean-room C23 with arena allocation and LLVM-C as
the backend. The base library, lexer, parser, checker (`xo check`: name
resolution and per-specialization type inference into side tables keyed by AST
node id), typed CFG IR (`xo ir`), and LLVM code generator/ORC LLJIT runner
(`xo run`, `xo llvm`, `xo build`) are in place.

## Architecture

- **Dynamic feel:** no type annotations required everywhere; return types and
  untagged integer literals are inferred.
- **Julia-style specialization:** each function is checked and compiled on
  first call for the concrete argument types it receives.
- **Single LLVM-C backend:** powers both `xo run` (in-process ORC LLJIT) and
  `xo build` (ahead-of-time object emission linked with `cc`/`lld`).
- **Pipeline:**
  - **Current:** `lex` → `parse` → `check` → `ir` → `region` → `verify` →
    `cache` (per-function BLAKE3 content-addressed PIC `.o` cache with
    `xo.h.<hex>` symbols and a tiny per-invocation glue object) → `llvmgen`
    straight to LLVM-C (typed non-SSA CFG with lexical scope markers, region
    inference/escape analysis, per-scope bump arenas, refcount fallback with
    explicit `retain`/`release`, lists, ranges, `for-in`, interpolated
    strings, range-fill pre-sizing, IR leaf inlining, and bounds-check
    elimination).
  - **Later:** Erlang-style live hot swap through a function-pointer table
    (the `xo.h.<64-hex>` symbols give each specialized function a stable
    per-function identity to slot into that table).

## Usage

```sh
xo run [-p|--profile] [--json] [--no-cache] [--watch] [--mem-limit <limit>] <file> [-- <args>]
xo bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] [--mem-limit <limit>] <file>
xo llvm <file>                                               # print verified LLVM IR for a program
xo build [-o <out>] [-p|--profile] [--json] [--no-cache] <file> # compile a program to a native executable
xo hash <file>                                               # print per-function BLAKE3 content hashes
xo cache stats|clear                                         # inspect or empty the BLAKE3 object cache
xo verify [--emit-smt] [--no-cache] [--timeout <ms>] <file> # prove contracts and runtime safety
xo ir <file>                                                 # lower, verify, and dump typed xo IR
xo lex <file>                                                # print tokens for a source file
xo parse <file>                                              # print the syntax tree of a source file
xo check <file>                                              # resolve names, infer types, and print each function instance
xo version                                                   # print the xo and LLVM versions
```

Passing `-p` / `--profile` to `xo run` or `xo build` writes a stage-by-stage
timing breakdown (and single-run region/RC allocation counters for `xo run`) to
`stderr` while keeping program output on `stdout`. `xo bench` compiles once,
runs one normal unmuted execution (muted under `--json`), warms up, and runs
auto-calibrated (or `-n <N>`) batched iterations to report `min`, `median`,
`mean`, `p95`, `max`, `runs/s`, compile total, and per-run allocation counters.
`--json` emits single-line JSON (`stderr` for `-p`, `stdout` for `xo bench`).
`xo run`, `xo bench`, and `xo build` share a Unison-style per-function compile
cache of relocatable PIC `.o` files keyed by a canonical 32-byte BLAKE3 hash of
each verified function's normalized `xo IR` (signature without function name,
structural types including shape names and field names/types/order, canonical
slots/values/blocks/scopes, region/RC placement, instruction flags, float bit
patterns preserving NaN payloads, string literal bytes, and callee hashes) plus
the compiler/target salt (schema version, object format version, `xo` and LLVM
versions, target triple, CPU, features, `default<O2>`, pointer width, and
endianness — intentionally excluding JIT/AOT mode). Source paths, comments,
formatting, local/parameter/function names, import aliases, and unrelated
functions are ignored.

Direct and mutual recursion are handled by decomposing the call graph into
Tarjan SCCs in reverse topological order. Multi-function SCCs order their
members deterministically by preliminary digest with bounded neighbor-rank
refinement; every member hash includes the SCC-wide sorted external callee
hashes and a shared SCC digest over all ordered member signatures, so editing
any member (or an external callee of any member) invalidates the entire SCC and
its transitive callers while unrelated and unchanged imported `std/` functions
remain cache hits.

Each cached object defines `xo.h.<64-hex>` with external linkage, calls other
xo functions as external `xo.h.<callee_hex>` declarations (preventing
cross-object inlining under `default<O2>`), and keeps printers, formatters,
list drop/eq helpers, and string globals internal/private so objects never
collide at link or JIT time. A small uncached per-invocation glue object emits
`xo.main_print`/`xo.main_bench` (JIT, only when `<main>` returns `str`, `[T]`,
or a shape) or C `main()` (AOT).

Entries live at `$XO_CACHE_DIR/v16/fn/<hh>/<64-hex>.o` (default
`$XDG_CACHE_HOME/xo` or `$HOME/.cache/xo`). Pass `--no-cache` or set
`XO_NO_CACHE=1` to bypass the cache. `xo cache stats` reports both new `.o`
entries and any leftover legacy `v1/*.xoc` files; `xo cache clear` deletes
both. `xo hash <file>` prints `fn <id> <name> <64-hex>` for every specialized
function (`<main>` for fn 0). `xo run -p` / `xo build -p` report
`cache <H> hit, <M> miss`, and `--json` includes `"hash"` (`<main>` digest),
`"cache_hits"`, `"cache_misses"`, and `"cache_hit"` (true when every needed
object was a hit). Use the release binary (`build/xo`, `-O2`) rather than the
sanitized debug binary (`build/debug/xo`) for realistic timings.

`xo ir` runs `lex` -> `parse` -> `check` -> `ir_lower` -> `ir_infer_regions` ->
`ir_verify` and
prints a deterministic text dump of the typed CFG (deduplicated string pool
entries with unambiguous `\xHH` escapes including NUL, function headers, typed
frame slots with owning `scope` ids and optional `region`/`rc` placement, basic
blocks with `scope.enter` / `scope.exit` and optional `region.enter` /
`region.exit` markers, block-local `%val` instructions, and terminators; the
format is documented in `src/ir/ir.h`).

`xo run` runs the full pipeline (`lex` -> `parse` -> `check` -> `ir` -> `region` -> `verify` -> `llvmgen`
-> `LLVMVerifyModule` -> `default<O2>` -> ORC LLJIT). There is no global scope
and no free `print`; output goes through `/ std/io` and `io.print(x)` (which
uses `std/io.xo` embedded via C23 `#embed` and calls the privileged
`runtime.print_value(x)` intrinsic). Top-level `^` never auto-prints; it infers
the process exit code: `unit` (no `^` or bare `^`) exits `0`, signed/unsigned
integers exit with their value (low 8 bits for POSIX status), and any other
type exits `1` (after releasing any RC-owned return value). `xo llvm` prints
the verified LLVM IR module before optimization. `xo build` emits a C `main()`
wrapper calling `xo.0` and returning the same inferred exit code, optimizes with
`default<O2>`, emits a PIC native object file, and links it with `CC` (default
`cc`) and `build/runtime/xo_rt.o` into `./<stem>` (or `-o <out>`).

`xo run`, `xo run --watch`, and `xo bench` track live and peak heap bytes across
regions, RC objects, list buffers, and scratch string builders, defaulting to a
memory cap of 50% of available Linux/cgroup v2 RAM (floored at 256 MiB when at
least 256 MiB is available). Pass `--mem-limit <limit>` or set `XO_MEM_LIMIT`
(`512M`, `2G`, `50%`, or `0` / `off` / `unlimited` to disable; `--mem-limit`
overrides `XO_MEM_LIMIT`). Executables produced by `xo build` run uncapped by
default and honor `XO_MEM_LIMIT` when set. Non-ASan builds also install a
`sigaltstack` guard that reports `xo runtime: stack overflow` and exits `1` on
runaway recursion.
All three print diagnostics with notes exactly as `xo check` does and exit 1
on any error. Integer division and remainder trap on zero (and signed
`INT_MIN / -1`, `INT_MIN % -1`); shift counts are masked to `bit_width - 1`;
float-to-int casts saturate (`llvm.fptosi.sat` / `llvm.fptoui.sat`); float
`!=` and `!==` are unordered (`fcmp une`); out-of-bounds or negative list
indexing (`list.get` / `list.set`) traps with `llvm.trap`.

`xo check` treats the file's top-level statements as an implicit `<main>`
function and checks each function when it is first called, once per
distinct tuple of argument types (a *specialization*). It prints every
instance with the type of each expression it checked; the format is
documented at the top of `src/types/check.c`. Today the checker covers
integers (`i8`..`i64`, `ui8`..`ui64`, `byte`), floats (`f32`, `f64`), `bool`,
literal and interpolated strings (`str`), tuples (`(T0, T1, ...)`, `.0`/`.1`
projection, destructuring), lists (`[T]`, indexing, `[]` append, `.len`,
structural equality), hash maps (`/ std/collections/map`), inclusive integer
ranges (`a..b` as `for-in` iterables), `for-in` loops, `/ std/io`
(`io.print(x)`), named shapes (`%`, `@`, `name{ ... }`, field access/assignment, methods, `.`,
structural equality, match arms, `#` constants), anonymous `{ k: v }` objects,
`bytes` (`b'...'`/`b"..."`), `duration` (`5s`, `10ms`, `100us`, `2m`, `1h`),
`locator` (`p'...'`/`p"..."`), indexed-element assignment paths
(`~ pts[i].x = v`, `~ xss[i][j] = v`, `~ pts[i].tags[] = v`), bindings,
conditionals, loops, value/option/result/union matches, `option(T)` functions,
`&` effect blocks (`& { ... }` and `& name = { ... }`), `+` spawn and `-` join
tasks, and direct/method calls, with no implicit conversions. First-class `..`
range values and list arithmetic/ordering operators are still reported as not
supported yet.

The rules it enforces:

- `^ value` returns. In a function, mixing valued `^ expr` with a bare `^` or
  falling off the end produces `option(T)` (or `result(option(T), Err)` when
  combined with `!`); values print as `some(v)` or `none`, match via `|` with
  both `$ v { ... }` and `: { ... }` arms, and support structural `==`/`!=`.
  Top-level scripts remain non-option (`^` sets the process exit code: `unit`
  -> `0`, integers -> value, anything else -> `1`, without printing).
- A return type is inferred from the `^` values using a simple fixpoint
  pass. The first concrete `^` sets the type and every other `^` must
  match it; untagged integer literals adopt that type (defaulting to
  `i64` if no concrete `^` decides it). If a function's return type
  still cannot be determined after the fixpoint settles (for example
  `^ f()`), it is reported once as "cannot infer" and gets an error type
  so callers do not cascade.
- Nested functions and lambdas capture outer `$`, `~`, and parameter
  bindings by value at closure creation time, including transitive
  captures through enclosing functions. Later `~` reassignments outside
  the closure do not change the captured copy, and a function cannot
  assign to an outer binding. Top-level `$` functions and `#` constants
  remain direct references.
- A name is bound before it is used. Function bodies may call each other
  in any order, so recursion and mutual recursion work, but the code
  around a function sees it only from its binding on: `$ a = b()` before
  `$ b = ...` is "used before its definition", and an inner block that
  ends before the binding may use the name for its own.
- Nothing is shadowed. Within one function, parameters included, `$` or
  `#` on a name already bound there is an error, in an inner block too,
  and `~` on it reassigns it (only a `~` binding or a parameter, and only
  with a value of the same type). A local may reuse the name of an outer
  `$` or `~`, which the body cannot see; `$` or `#` on an outer function or
  constant is an error. A parameter may reuse any name.
- `#` binds a compile-time constant: a `SCREAMING_SNAKE_CASE` name and a
  value made of literals, other constants, function literals, operators,
  and casts.
- An untagged integer literal adopts the integer type of the other
  operand, the matched value, the `~` target, or the return type, and must
  fit it: with `n` an `i8`, `n + 1` is fine and `n + 200` is not. A minus
  directly on the literal is part of its value (`n + -128` fits); one
  further out negates at run time (`-(128)` does not). Two explicit widths
  never mix, and a width tag carries the sign (`<i32> -32`, not
  `-<i32> 32`).
- A value of type unit cannot be bound or passed.
- Named shapes (`% name { ... }`) are file-scope stack value types (copied on
  binding, assignment, argument passing, and return; no heap allocation). `@`
  blocks add members in any order relative to `%`. A shape body holds
  single-item `$`/`~`/`#` bindings; function-literal members are methods and
  all other members are fields. Field defaults must be compile-time constants.
  Fields with no default are required in `name{ ... }` literals, and their
  types are fixed for the whole program (from default, first literal/use, or
  settled to `i64` for untagged integer literals). Methods are closed, take the
  receiver `.` as an implicit first argument (specialized as
  `shape.method(shape, args)`), and a plain method that falls off the end
  returns `.`. Field writes (`~ x.f = v`, `~ .a.b = v`, `~ pts[i].x = v`,
  `~ xss[i][j] = v`, `~ pts[i].tags[] = v`) require a `~` binding or parameter
  root and `~` fields along the entire path. Direct or indirect
  value-containment cycles are rejected. Shapes support structural
  `==`/`!=`/`===`/`!==` (including lists of shapes, rejecting shapes that hold
  functions, closures, or task handles), `match` by `%` and value arms, and `#`
  constants (including field defaults and field reads on constant shapes).
  Ordering and arithmetic on shapes are not supported.
- Anonymous `{ k: v }` objects are structural stack value types with the same
  copy semantics as named shapes. Field order does not affect the type: fields
  are sorted byte-wise for layout and printing (`{ a: 1, b: "x" }`, `{}` for
  empty), and every field is mutable (`~`). They support field access/writes,
  structural equality, match value arms, and `#` constants, and have no methods
  or invariants.
- `bytes` (`b'...'` pure, `b"..."` rich with escapes and `{expr}`
  interpolation) and `locator` (`p'...'` pure, `p"..."` rich) share the
  `{ ptr, i64 len, ptr owner }` fat-slice representation and region/RC rules of
  `str`. Both support `.len`, byte-wise `==`/`!=`/`===`/`!==`, unsigned
  byte-wise `<`/`<=`/`>`/`>=`, `match`, `#` constants, map keys, and shape
  fields, printing as `b"..."` and `p"..."` with `"`, `\`, and non-printable
  bytes escaped as `\xHH`. `bytes` additionally supports `+` concatenation,
  bounds-checked byte indexing `b[i] -> ui8` (immutable), and `* x: b` byte
  iteration. Neither converts implicitly to or from `str`.
- `duration` (`us`, `ms`, `s`, `m`, `h`, e.g. `100us`, `5010ms`, `5s`, `2m`,
  `1h`, `0x10s`) is an `i64` nanosecond count supporting `+`, `-`, unary `-`,
  equality, ordering, `match`, `#` constants, map keys, and shape fields,
  printing with the largest exact unit (`0s`, `5010ms`, `5s`, `2m`, `1h`, or
  `ns` with a leading `-` when negative). Durations never mix with integers.
- Strings (`str`) are immutable `{ ptr, i64 len, ptr owner }` UTF-8 fat slices,
  where `len` is the byte length. `owner` is `NULL` for static constant-pool
  literals and region-allocated strings, and points to an `xo_rc_alloc` payload
  for RC-allocated strings (and slices sharing an RC source), so
  `xo_rc_retain`/`xo_rc_release` are no-ops on `NULL`. Pure `'...'` strings
  keep raw bytes and never interpolate; rich `"..."` strings decode `\n`, `\t`,
  `\r`, `\\`, `\"`, `\{`, `\}`, and `\xHH`/`\XHH`, and split unescaped `{expr}`
  holes in a later pass. Hole expressions may be any printable type (integers,
  floats, `bool`, `str`, shapes, lists, tuples, maps) and format identically to
  `io.print(x)`. Strings support `==`, `!=`, `===`, `!==` (byte-wise via
  `xo_str_eq`), unsigned byte-wise lexicographic `<`, `<=`, `>`, `>=` (via
  `xo_str_cmp`), `+` concatenation on two `str` values (no implicit
  conversion), `s.len` (`i64`), bounds-checked byte indexing `s[i]` (`ui8` /
  `byte`, trapping on negative or out-of-range indices; `~ s[i] = v` is
  rejected because strings are immutable), `* b: s { ... }` byte iteration,
  `match` with `:` default, `#` constants (literals only), and shape fields.
- Lists (`[T]`) are primitive reference-semantic heap objects (`xo_list_t`:
  `{ data, len, cap, owner, region }`). Binding, assignment, passing,
  returning, and storing in a shape field copy the reference; copying a shape
  that holds a list shares that list. Because lists are primitive, binding a
  list with `$` makes both the binding and its elements immutable (`~ xs[i] = v`
  and `~ xs[] = v` require `~` or a parameter). Empty `[]` adopts its element
  type from context (other operand, `~` target, return type, shape field, or
  outer list literal). `xs.len` returns `i64`. `xs[i]` and `~ xs[i] = v` check
  bounds as unsigned against `len` and trap on negative or out-of-range
  indices; `~ xs[] = v` appends, growing capacity `0 -> 4 -> x2` from the
  list's owning region (or `realloc`/aligned alloc for RC lists).
  `~ obj.f[] = v` and `~ .f[i] = v` follow the normal field-write mutability
  rules. Lists support structural `==`/`!=`/`===`/`!==`, including lists of
  comparable shapes.
- Tuples (`(T0, T1, ...)`) are immutable stack value types of two or more
  elements (no trailing comma; single `(expr)` remains grouping). Elements are
  projected by 0-based index (`t.0`, `t.1`, nested `t.0.1`) or destructured via
  `$ (a, b) = expr`, `~ (a, b) = expr` (declaring new mutable bindings or
  reassigning existing `~`/parameter bindings), and `* (k, v): xs { ... }`,
  with `_` discard and nested patterns (`#` constant destructuring is rejected).
  Tuples print/interpolate as `(e0, e1)` (with strings quoted), support
  element-wise structural `==`/`!=`/`===`/`!==`, and may be used as map keys
  when all element types are valid map keys.
- Hash maps (`/ std/collections/map`) are standard-library reference-semantic
  heap objects (`xo_map_t`: compact insertion-ordered entry table plus a
  power-of-two open-addressed index table hashed with kind-tagged SipHash-2-4;
  there is no map-literal syntax, keeping `{ k: v }` reserved for objects).
  Because maps are standard-library types rather than primitive types, `$ m`
  only prevents reassigning `m` itself (`~ m = other` requires `~ m`), and
  mutating methods (`put`, `remove`, `seed`) are allowed through `$`.
  `$ m = map.make()` specializes per call site from key/value operations in the checker's fixpoint
  pass (an untouched empty map settles to `map(i64, i64)`), and
  `map.from_indexed(xs)` keys a list by `i64` index. Valid keys are integers,
  `bool`, `str`, tuples of valid keys, and unions of valid keys (mixed keys such
  as `1` and `'1'` on one map widen `K` automatically and stay distinct).
  Methods: `m.put(k, v)` (fluent, returns `m`), `m.get(k)` -> `option(V)`,
  `m.remove(k)` -> `option(V)`, `m.has(k)` -> `bool`, `m.len()` -> `i64`,
  `m.is_empty()` -> `bool`, `m.seed(k0, k1)` -> `result(map(K, V), str)`
  (`ok(m)` when empty, `err("cannot reseed non-empty map")` otherwise),
  `m.keys()` -> `[K]`, `m.values()` -> `[V]`, `m.entries()` / `m.to_list()` ->
  `[(K, V)]`, `m.hash_key(k)` -> `ui64`, and `m.bucket_index(k)` -> `i64`.
  Maps allocate in the enclosing region when non-escaping without RC elements
  and promote to RC otherwise, print/interpolate in deterministic insertion
  order (`map{}` / `map{ "a": 1, "b": 2 }`), and support order-independent
  structural `==`/`!=`/`===`/`!==` when `V` is comparable.
- Inclusive integer ranges (`a..b`) are valid only as `for-in` iterables;
  descending ranges iterate zero times, and iteration guards against overflow
  at the integer type's maximum (`cur < end` before incrementing).
- `for-in` (`* x: iterable { ... }`) binds `x` immutably in the loop body
  scope (no shadowing). Over a list, length is re-read on each check so appends
  during the loop are visible. `<`, `>`, and `^` exit the body scope (and its
  per-iteration region) cleanly.
- Heap lifetime and RC ownership: non-escaping lists and interpolated strings
  live in the innermost enclosing scope's `xo_region_t` bump arena and are
  freed in bulk on `region.exit`. Values that escape (returned, stored into
  an outer scope or across a loop, passed to an escaping parameter, or
  containers receiving RC-capable elements) promote to `xo_rc_alloc`. For
  values that may be RC-owned, the compiler inserts explicit `retain`,
  `release`, `release.slot`, and `clear.slot` IR instructions
  (`src/ir/rc/rc.c`): producers yield 1 owned ref, and what is read from a
  slot, field, or list is only borrowed until something keeps it. The last read
  of a slot moves its ref out and clears the slot, returns transfer ownership to
  the caller, overwrites release the old value, and scope exits release owned
  RC slots (zeroed on entry and on release to prevent double-frees). Memory for
  these values comes from `runtime/xo_heap.c`, where each thread keeps what it
  frees, since tasks often free what another thread allocated.
- Modules (`/` import, `\` export): each import binds its last path segment
  (`/ std/io` binds `io`, `/ ./math` binds `math`). Relative imports resolve to
  `<path>.xo` or a directory module (sorted `*.xo` files with unioned exports).
  Private names stay module-local; only `\ name` / `\ a, b` exports are visible
  via `mod.name` (or `mod.shape{ ... }`). Standard library modules (`std/io`,
  `std/str`, `std/os`, `std/fs`, `std/time`, `std/regex`, `std/collections/map`) are versioned with the compiler
  and embedded via C23 `#embed` (override with `XO_STD_DIR`). `std/str` exports
  `from`, `len`, `is_empty`, `cat`, `contains`, `starts_with`, `ends_with`,
  `get`, `slice`, `trim`, `to_lower`, `to_upper`, `split`, `replace`, `join`,
  `repeat`, `parse_int`, `parse_float`, `find`, `find_byte`, `find_last_byte`, `count_byte`, `cut`,
  `of_byte`, and `decode`.
  `std/io` also writes without a newline (`write`, `write_range`), writes to
  stderr (`eprint`), reads stdin (`read`, `read_lines`), and collects what a task
  writes (`hold`, `held`); `std/os` has `args`,
  `env`, `run`, and `limit_threads`; `std/fs` has `read`, `read_upto`, `map`, `list`, `kind`,
  `stat`, and `real`, whose failures are `result` errors. `std/regex` has
  `compile`, `has`, `find`, `find_all`, `lines`, `replace`, and more on top of
  the engine in `runtime/regex/`, in the syntax of Perl. These are rows of one
  table of runtime calls
  (`src/types/rtcall.c`) that share one IR instruction. `/ runtime` is restricted to
  embedded `std/` sources. There is no free `print`; import `/ std/io` and call
  `io.print(x)`.
- `&` effect blocks (`& { ... }` and `& name = { ... }`) create a nested scope
  that auto-unwraps calls and method calls of type `result(Ok, Err)`,
  `option(T)`, and `result(option(T), Err)` in `$` bindings, `~` assignments,
  expression statements, and `^` operands, stopping at the first error or
  `none` (producing `none` for option-only blocks or `ok(none)` when combined
  with `result`). Inside an effect block, `^` and `!` end the block rather
  than the enclosing function (falling off the end succeeds with unit). A bound
  block binds `name` immutably after the block: to the success type if it cannot
  fail, to the error type if it has no success exit, to `option(T)` when only
  `option` short-circuits occur, or to `result(Ok, Err)` whenever both success
  and error exits exist (even when `Ok` and `Err` are the same type, with union
  `Ok` or `Err` when multiple types occur). An unbound block propagates failure
  to the nearest enclosing effect block, as a `!` (or bare `^` for `option`) of
  the enclosing function, or to stderr with exit status 1 at the top level.
- `+` spawn and `-` join tasks run concurrently on a lazy pthread worker pool
  (`min(online CPUs, 16)`, bounded queue with inline helping to avoid deadlock):
  - Spawn forms: `+ name = { ... }`, `+ name = () { ... }`,
    `+ name = () [caps] { ... }`, `+ name = f(args)` / `+ name = obj.m(args)`,
    and their unbound forms (`+ { ... }`, `+ f(args)`, etc.). Call-body
    arguments are evaluated in order in the spawner before spawning. Captures
    follow closure by-value semantics; optional `[caps]` validates visible names
    without restricting automatic capture; all task captures and call arguments
    are placed on the RC heap. `^` and `!` inside a task body end that task.
  - Handle type: `task(Ok, Err)` (`task(T, never)` when the body cannot fail).
    Handles are first-class values (bind, pass, return, store in lists/shapes,
    capture), cannot be printed, interpolated, compared with `==`/`!=`, or used
    in contracts, and are never auto-unwrapped by name.
  - Join forms: `- h`, `- r = h`, `- { ... }`, `- r = { ... }`. Joining a handle
    waits for completion; `- r = h` binds plain `Ok` if `Err` is `never`, `Err`
    if `Ok` is `never`, or `result(Ok, Err)` otherwise. Inside `&`, `- v = h` on
    a fallible handle auto-unwraps `v : Ok` and stops `&` on error (infallible
    `task(result(...), never)` is not double-unwrapped); unbound `- h` and
    `- { ... }` propagate failure like unbound `&`, while bound `- r = { ... }`
    is always an error boundary. Joining the same handle twice is a static error
    on a straight-line path and a runtime fatal (`xo runtime: task joined twice`)
    otherwise.
  - Join blocks (`- { ... }`, `- r = { ... }`) track ownership dynamically on a
    per-thread frame stack (including tasks spawned by called helpers) and wait
    for unjoined owned tasks in spawn order on any exit; the first failed task
    in spawn order fails the block.
  - Detaching, nested spawns, and process exit: dropping a handle detaches the
    task (which keeps running). A task waits for its own unjoined child tasks
    before finishing, failing with `"task failed: <child error>"` if any child
    failed. Before process exit, the runtime waits for all remaining tasks; if
    any detached task failed and the exit code would otherwise be 0, each
    failure is printed to stderr in completion order and the process exits 1.
- Code that can never run is an error: anything after a `^`, a `!`, a `<`
  or a `>` in the same block, after an if / else chain or a match none of
  whose branches reaches its end, or after a `*` loop with no condition
  and no `<` that can run. Conditions are not evaluated, so `? _ { ... }` can run. The
  unreachable code is reported once and not checked further.

An error the type check finds inside a function is followed by one note
per call that led to it, innermost first, back to the call in the
script:

```
add.xo:2:5: error: mismatched operand types for '+': i64 and f64 (no implicit conversion)
add.xo:5:9: note: in add(i64, f64), called here
```

Calls with the same argument types share one instance, so the note names
the first of them. A chain of more than 8 calls shows the first 7 and the
outermost, and says how many it leaves out. Errors reported by the resolve
pass (such as unreachable code) have no notes.

## Contracts

Functions, loops and shapes can say what must hold. The clauses sit in a
comma-separated `[ ... ]` list between the header and `{`, and add no keywords:

```
$ clamp = (x, lo, hi) [
  ? lo <= hi,
  ^ . >= lo && . <= hi
] {
  ? x < lo {
    ^ lo
  }
  ? x > hi {
    ^ hi
  }
  ^ x
}

% Range [? .lo <= .hi] {
  ~ lo
  ~ hi
}

* i: 0..xs.len - 1 [? best >= 0 && best < xs.len] {
```

| Clause | On | Holds |
| --- | --- | --- |
| `?` | function | when it is called |
| `^` | function | of the value `^` returns, which is `.` |
| `!` | function | of the value `!` returns, which is `.` |
| `?` | `%` shape | of every value built, and after every field write; `.` is the value |
| `?` | loop | on entry and after every iteration |

Each clause must be `bool` and pure: no printing, sleeping, clock, list
writes, tasks (`+`/`-`), function values or captured variables. Several clauses are checked
separately and must all hold. A loop invariant cannot use the loop variable. A
shape invariant is checked after each field write, so two fields that must
change together cannot be updated one at a time: build a new value instead.

`xo run` and `xo build` check every clause as the program runs. One that fails
ends the program with status 1. For example, `half.xo` breaks its own promise
at zero:

```
$ half = (n) [
  ? n >= 0,
  ^ . < n
] {
  ^ n / 2
}

half(0)
```

```
xo runtime: half.xo:3: postcondition of 'half' failed: ^ . < n
```

Clauses inside `[ ... ]` are always comma-separated; newlines are up to the
user, both inside and around `[ ... ]`, and `[]` is allowed.

### `xo verify`

`xo verify` tries to prove, for every input, that no contract fails, no list
index is out of bounds and no division traps: the divisor is never zero, and a
signed `/` or `%` never takes the type's minimum by `-1`. A precondition such
as `? b > 0` rules out both. It needs
[`z3`](https://github.com/Z3Prover/z3) on `PATH`, and starts it once per run.
`--emit-smt` prints the SMT-LIB2 instead and needs no `z3`.

For `half.xo` it says:

```
ok      main: 1 obligation
FAIL    half(i64)
  half.xo:3: postcondition of 'half' failed: ^ . < n, at half.xo:5
    counterexample: n = 0
1 ok, 1 failed, 0 unknown
```

It exits 0 only when everything is proven. `unknown` means it could not decide:
floats, comparing lists by content, calls of function values, values a closure
captured, the clock, recursion without a contract, what a loop changes and no
invariant describes, what a call changes or returns and no contract states, a
list concurrently written by a spawned task while another thread reads or writes
it, or a solver timeout (`--timeout`, 2000 ms by default). A task body is proved
under its spawn-site captures; joining a task or exiting a join block assumes
its ok/err postconditions (interleavings are not proved). A contract that is never
reached is `unknown` too: that of a function nothing calls (functions are only
type-checked when called), or the invariant of a shape nothing builds. Proofs
are cached under `v<schema>/verify/`, so unchanged functions verify at once.

Verification is modular. A caller sees only a callee's contract, and a loop
only its invariants (a function with no contract and no loop is evaluated in
place). When the solver finds a counterexample, `xo verify` first rules out a
call returning a list the caller kept to itself (one it made, received as an
unaliased parameter, or got from an earlier call that took no list), and then
runs the function on the solver's inputs with printing and sleeping muted.
`FAIL` is reported only when that run breaks the obligation; if the run passes
or cannot finish (for example because a callee's postcondition or a loop
invariant said too little), the obligation is `unknown`. What it assumes:

- Termination is not proven: a postcondition is shown to hold if the function
  returns.
- What a function calls does not trap. The callee is reported on its own, so
  a caller can read `ok` while its callee reads `FAIL`; the exit status covers
  both.
- A list holds at most 2^62 elements.
- Printing and sleeping change no value.

## Requirements

- A C23 compiler (GCC or Clang)
- LLVM, with `llvm-config` on your `PATH` (developed against LLVM 23)
- GNU Make
- [`just`](https://github.com/casey/just) (optional)

If `llvm-config` isn't on your `PATH`, point the build at it:
`make LLVM_CONFIG=/path/to/llvm-config`.

## Building

```sh
make             # release build: build/xo and build/runtime/xo_rt.o
make debug       # -g -O0 with ASan and UBSan: build/debug/xo and build/runtime/xo_rt.o
make test        # unit tests, CLI smoke tests, and lexer, parser, checker, IR, run/llvm, build and verify golden tests
make bench       # cross-language benchmark suite (xo vs C/Rust/Go/JS/Python)
make bench-check # build all benchmarks and verify byte-for-byte stdout parity
make clean       # remove build/
```

Release and debug builds use separate object trees (`build/obj` and
`build/debug/obj`), so you can switch between them without a clean.

With `just`:

```sh
just build         # make
just debug         # make debug
just test          # make test
just bench         # make bench (forwards extra args to benchmarks/run.py)
just bench-check   # make bench-check
just clean         # make clean
just run version   # build, then run build/xo with the given arguments
```

## Layout

```
src/main.c     thin CLI entry point and command dispatch
src/cli/       subcommand implementations (`io`, `cmds`, `pipeline`, `run`, `build`, `watch`, `verify`)
src/report.c   human-readable and JSON printers for profiling and `xo bench`
src/base/      arena allocator, string slices, growable arrays, hash map, BLAKE3 (`blake3`), monotonic timer (`time.h`)
src/cache/     per-function content-addressed on-disk `.o` cache, and proven verdicts (`cache`)
src/smt/       SMT-LIB2 verifier behind `xo verify`: `sorts`, `effects`, `encode`, `inst`, `calls`, `run`, `solver`
src/modules/   module loader (`loader/{io,resolve,loader}`), and C23 `#embed` stdlib (`std_embed`)
std/           versioned xo standard library (`std/io.xo`, `std/str.xo`, `std/os.xo`, `std/fs.xo`, `std/time.xo`, `std/regex.xo`, `std/collections/map.xo`)
examples/      small programs, and `ripgrep/`, a port of ripgrep in several modules
src/syntax/    `lexer/{lexer,scan}`, `parser/{parser,nodes,expr,stmt}`, and `ast`
src/types/     `types/{types,literal,string}`, `rtcall`, `scope/{table,expr,const,stmt,scope,interp,reach,shapes}`, `check/{sym,expr,expr_list,stmt,specialize,diag,interp,print,shapes,methods,check}` (umbrella headers stay at `src/types/{types,scope,check}.h`)
src/ir/        `ir/{types,inst,module}.h` (re-exported by `ir.h`), `lower/`, `region/`, `rc/`, `borrow`, `presize`, `inline/`, `bounds/`, `hash/`, `verify/`, and `print`
src/llvmgen/   `emit/{types,inst,inst_heap,inst_map,fn,object}`, `ops`, `print/{fmt,compound}`, `inline_list`, `inline_rc`, `jit/{jit,exec}`, `hotswap/{slots,reload,hotswap}`, and `aot`
runtime/       standalone C23 runtime (`xo_print`, `xo_alloc`, `xo_heap`, `xo_list`, `xo_map`, `xo_strbuf`, `xo_mem`, `xo_rt_hotswap`, `xo_task`, `xo_sys`, public `xo_rt.h`), and `regex/`: `parse`, `compile`, `finder` (prefilters), `dfa`, `vm`, `unicode` with `tables.h` (written by `tables.pl`), and `regex` (the calls of `std/regex`)
tests/unit/    unit tests mirroring every `.c` file under `src/` and `runtime/` (`tests/unit/<dir>/<name>.c`)
tests/golden/  golden test suites and fixtures (`lex`, `parse`, `check`, `ir`, `emit`, `run`, `verify`, `*.sh`)
tests/         shared harness (`test.h`, `run_suites.sh`) and CLI/cache/watch/mem_limit/verify integration tests (`{cli,cache,watch,mem_limit,verify,ripgrep}.sh`); the verify ones that need a solver are skipped without `z3`
benchmarks/    scaled cross-language benchmarks modeled on `examples/` and the `run.py` comparison harness
NORTHSTAR.md   design direction and language grammar
```

All compiler data is allocated from arenas (`src/base/arena.h`) and released
together, so there are no per-object frees. The exceptions are scratch
buffers that grow with `realloc()`: the driver's source read, the lexer's
tokens, and the parser's nodes and child lists. Each is copied into the
arena once, at its exact size, and freed before returning.

## License

Licensed under the [MIT License](LICENSE).
