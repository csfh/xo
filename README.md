# xo

xo is a small programming language with a compiler written in C23 that uses
LLVM as its backend. The grammar has significant newlines and statements that
start with a sigil: `$`, `#`, and `~` bindings/assignments, `?` conditionals,
`*` loops, `|` matches, and `+` / `-` to spawn and join tasks. The full grammar
is in [`NORTHSTAR.md`](NORTHSTAR.md#grammar).

The compiler is written in clean-room C23 with arena allocation and LLVM-C as
the backend. The base library, lexer, parser, checker (`xo check`: name
resolution and per-specialization type inference into side tables keyed by AST
node id), typed CFG IR (`xo ir`), and LLVM code generator/ORC LLJIT runner
(`xo run`, `xo emit-ir`, `xo build`) are in place.

## Architecture

- **Dynamic feel:** no type annotations required everywhere; return types and
  untagged integer literals are inferred.
- **Julia-style specialization:** each function is checked and compiled on
  first call for the concrete argument types it receives.
- **Single LLVM-C backend:** powers both `xo run` (in-process ORC LLJIT) and
  `xo build` (ahead-of-time object emission linked with `cc`/`lld`).
- **Pipeline:**
  - **Current:** `lex` → `parse` → `check` → `ir` → `region` → `verify` → `llvmgen`
    straight to LLVM-C (typed non-SSA CFG with lexical scope markers, region
    inference/escape analysis, per-scope bump arenas, and refcount fallback).
  - **Later:** connect lists and computed strings in Step 3c through
    `ir_type_needs_heap()` and `ir_inst_allocates()`, add BLAKE3
    content-addressed caching keyed by `(content hash, argument types)`, and
    Erlang-style live hot swap through a function-pointer table.

## Usage

```sh
xo run <file>              # compile and run a program via ORC LLJIT
xo emit-ir <file>          # print verified LLVM IR for a program
xo build <file> [-o <out>] # compile a program to a native executable
xo ir <file>               # lower, verify, and dump typed xo IR
xo lex <file>              # print tokens for a source file
xo parse <file>            # print the syntax tree of a source file
xo check <file>            # resolve names, infer types, and print each function instance
xo version                 # print the xo and LLVM versions
```

`xo ir` runs `lex` -> `parse` -> `check` -> `ir_lower` -> `ir_infer_regions` ->
`ir_verify` and
prints a deterministic text dump of the typed CFG (deduplicated string pool
entries with unambiguous `\xHH` escapes including NUL, function headers, typed
frame slots with owning `scope` ids and optional `region`/`rc` placement, basic
blocks with `scope.enter` / `scope.exit` and optional `region.enter` /
`region.exit` markers, block-local `%val` instructions, and terminators; the
format is documented in `src/ir/ir.h`).

`xo run` runs the full pipeline (`lex` -> `parse` -> `check` -> `ir` -> `region` -> `verify` -> `llvmgen`
-> `LLVMVerifyModule` -> `default<O2>` -> ORC LLJIT) and
prints the script's result (nothing for `unit`, `|` / `_` for `bool`, decimal
for integers, round-trip precision for floats, raw bytes for `str`, and
`name{ f1: v1, f2: v2 }` for named shapes, or `name{}` when empty, with `str`
fields double-quoted and `"`/`\` escaped). `xo emit-ir` prints the verified
LLVM IR module before optimization. `xo build` emits a C `main()` wrapper calling
`xo.0` and the shared `xo_print_*` / `xo_write_*` / `xo_str_eq` helpers from
`runtime/`, optimizes with `default<O2>`, emits a PIC native object file, and
links it with `CC` (default `cc`) and `build/runtime/xo_rt.o` into `./<stem>`
(or `-o <out>`).
All three print diagnostics with notes exactly as `xo check` does and exit 1
on any error. Integer division and remainder trap on zero (and signed
`INT_MIN / -1`, `INT_MIN % -1`); shift counts are masked to `bit_width - 1`;
float-to-int casts saturate (`llvm.fptosi.sat` / `llvm.fptoui.sat`); float
`!=` and `!==` are unordered (`fcmp une`).

`xo check` treats the file's top-level statements as an implicit `<main>`
function and checks each function when it is first called, once per
distinct tuple of argument types (a *specialization*). It prints every
instance with the type of each expression it checked; the format is
documented at the top of `src/types/check.c`. Today the checker covers
integers (`i8`..`i64`, `ui8`..`ui64`, `byte`), floats (`f32`, `f64`), `bool`,
literal strings (`str`), builtin `print(x)`, named shapes (`%`, `@`,
`name{ ... }`, field access/assignment, methods, `.`), bindings, conditionals,
loops, value matches, and direct/method calls, with no implicit conversions.
Other constructs (byte strings, locators, lists, anonymous objects, indexing,
tasks, imports, `!` error returns, option-shaped functions, and so on) are
reported as not supported yet.

The rules it enforces:

- `^ value` returns. A bare `^` returns unit, and so does reaching the
  end of the body, except in a function that also returns values, where
  either would be "none" (option-shaped functions are not supported yet
  and are reported once). At the top level `^` gives the script's result.
- A return type is inferred from the `^` values using a simple fixpoint
  pass. The first concrete `^` sets the type and every other `^` must
  match it; untagged integer literals adopt that type (defaulting to
  `i64` if no concrete `^` decides it). If a function's return type
  still cannot be determined after the fixpoint settles (for example
  `^ f()`), it is reported once as "cannot infer" and gets an error type
  so callers do not cascade. A call to an option-shaped function is an
  error whatever its arguments.
- Functions are closed. A body may use its parameters and locals, `#`
  constants, and functions bound in any block around it. Any other outer
  binding, a top-level `$` or `~` included, is a capture: pass the value
  in as an argument. A function cannot assign a global.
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
  returns `.`. Field writes (`~ x.f = v`, `~ .a.b = v`) require a `~` binding
  or parameter root and `~` fields along the entire path. Direct or indirect
  value-containment cycles are rejected. Equality, ordering, arithmetic, match,
  and `#` constants on shapes are not supported yet.
- Literal strings (`str`) are immutable `{ ptr, i64 }` UTF-8 fat slices backed
  by private constant globals (no heap, no NUL requirement). Pure `'...'`
  strings keep raw bytes; rich `"..."` strings decode `\n`, `\t`, `\r`, `\\`,
  `\"`, `\{`, `\}`, and `\xHH`/`\XHH` (unescaped `{` interpolation is rejected).
  Strings support `==`, `!=`, `===`, `!==` (byte-wise via `xo_str_eq`), `match`
  with `:` default, `#` constants, and shape fields. Ordering and arithmetic on
  strings are not supported yet.
- `print(x)` is a builtin taking one printable value (integers, floats, `bool`,
  `str`, or named shapes) and returning `unit`. It cannot be used as a value or
  shadowed at file scope.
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

## Requirements

- A C23 compiler (GCC or Clang)
- LLVM, with `llvm-config` on your `PATH` (developed against LLVM 23)
- GNU Make
- [`just`](https://github.com/casey/just) (optional)

If `llvm-config` isn't on your `PATH`, point the build at it:
`make LLVM_CONFIG=/path/to/llvm-config`.

## Building

```sh
make          # release build: build/xo and build/runtime/xo_rt.o
make debug    # -g -O0 with ASan and UBSan: build/debug/xo and build/runtime/xo_rt.o
make test     # unit tests, CLI smoke tests, and lexer, parser, checker, IR, run/emit-ir, and build golden tests
make clean    # remove build/
```

Release and debug builds use separate object trees (`build/obj` and
`build/debug/obj`), so you can switch between them without a clean.

With `just`:

```sh
just build    # make
just debug    # make debug
just test     # make test
just clean    # make clean
just run version   # build, then run build/xo with the given arguments
```

## Layout

```
src/main.c     command-line driver
src/base/      arena allocator, string slices, growable arrays, hash map
src/syntax/    lexer and parser
src/types/     checker: interned types, scopes and symbols, specialization
src/ir/        typed CFG (xo IR), verifier, dump, lowering, and region inference (`region.{h,c}`)
src/llvmgen/   LLVM-C code generation, verification, optimization, ORC LLJIT, and AOT object emission
runtime/       standalone C23 runtime (value formatting, string equality, per-scope bump arenas, and RC fallback heap)
tests/         unit tests, one program per file
NORTHSTAR.md   design direction and language grammar
```

All compiler data is allocated from arenas (`src/base/arena.h`) and released
together, so there are no per-object frees. The exceptions are scratch
buffers that grow with `realloc()`: the driver's source read, the lexer's
tokens, and the parser's nodes and child lists. Each is copied into the
arena once, at its exact size, and freed before returning.
