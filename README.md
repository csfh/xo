# Axon

Axon is a small programming language that compiles to native code. You write no types, and
the compiler finds them. Statements start with a sign instead of a keyword. The command is
`xo`, which is short for Axon, and source files end in `.xo`.

```
/ std/io

% point {
  $ x = 0
  $ y = 0
}

@ point {
  $ plus = (other) {
    ^ point{ x: .x + other.x, y: .y + other.y }
  }
}

$ half = (n) [? n >= 0] {
  ? n % 2 != 0 {
    ! "{n} is odd"
  }
  ^ n / 2
}

$ p = point{ x: 1, y: 2 }.plus(point{ x: 3, y: 4 })
io.print(p)                      ; point{ x: 4, y: 6 }

* n: [4, 5] {
  | half(n) {
    $ h {
      io.print("half of {n} is {h}")
    }
    ! problem {
      io.print(problem)          ; 5 is odd
    }
  }
}
```

- **No type annotations.** Each function is checked and compiled for the types it is called
  with, as in Julia. Nothing is converted behind your back.
- **Errors are values.** `!` returns one, `&` blocks stop at the first, and one that nothing
  looks at is a compile error.
- **Tasks** start with `+` and are joined with `-`. They cannot change each other's lists and
  maps.
- **Contracts** in `[ ... ]` are checked while a program runs, and `xo verify` tries to prove
  them for every input.
- **C libraries** work from their headers: `/ c/sqlite3`.
- **Live code swapping:** `xo run --watch` replaces functions while the program runs, as in
  Erlang.
- **A standard library** with files, JSON, regular expressions, HTTP, and more.

The compiler is written in C23 and uses LLVM for `xo run` and `xo build` alike. The code is
version 0.1.0, and the language still changes.

[Getting started](#getting-started) · [Commands](#commands) · [The language](#the-language) ·
[Standard library](#standard-library) · [C libraries](#c-libraries) · [Contracts](#contracts) ·
[How it works](#how-it-works) · [Working on Axon](#working-on-axon)

## Getting started

You need:

- Linux
- Clang 21 or newer, as `clang` or `clang-23` and the like on your `PATH`. `make test` also
  needs its sanitizers (`compiler-rt`, or `libclang-rt-23-dev` on Debian and Ubuntu). GCC 15
  or newer works too.
- LLVM, with `llvm-config` on your `PATH` (developed against LLVM 23)
- GNU Make
- For programs that import `c/..`: libclang (package `clang`, or `libclang-dev` on Debian and
  Ubuntu) and `pkg-config`. Nothing else needs them.
- [`just`](https://github.com/casey/just) (optional)
- For `xo verify`: [`z3`](https://github.com/Z3Prover/z3) on your `PATH`
- For programs that use `https`: OpenSSL 3 or 4, which is loaded when a program first needs it

```sh
make                             # build/xo, and build/runtime/axon_rt.o for `xo build`
build/xo run examples/fib.xo     # compile and run a program
build/xo build examples/fib.xo   # make the executable ./fib
```

If `llvm-config` isn't on your `PATH`, point the build at it:
`make LLVM_CONFIG=/path/to/llvm-config`. `make CC=/path/to/clang` picks another compiler, and
`make CC=gcc` builds with GCC.

[`examples/`](examples/) has programs to start from: `fib.xo`, `shapes.xo`, `tasks.xo`,
`maps.xo`, two that use C libraries in `c/`, and a port of ripgrep. How to write Axon that
looks like the rest is in [`docs/idiomatic.md`](docs/idiomatic.md).

## Commands

```sh
xo run [-p|--profile] [--json] [--no-cache] [--watch] [--mem-limit <limit>] <file> [-- <args>]
xo bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] [--mem-limit <limit>] <file>
xo llvm <file>                                               # print verified LLVM IR for a program
xo build [-o <out>] [-p|--profile] [--json] [--no-cache] <file> # compile a program to a native executable
xo hash <file>                                               # print per-function BLAKE3 content hashes
xo cache stats|clear                                         # inspect or empty the BLAKE3 object cache
xo verify [--emit-smt] [--no-cache] [--timeout <ms>] <file> # prove contracts and runtime safety
xo ir <file>                                                 # lower, verify, and dump typed Axon IR
xo lex <file>                                                # print tokens for a source file
xo parse <file>                                              # print the syntax tree of a source file
xo check <file>                                              # resolve names, infer types, and print each function instance
xo fmt [--check] [<file or folder>...]                       # format source files, by default all in this folder and below
xo lsp                                                       # tell an editor about errors, types and places
xo syntax [-o <file>]                                        # emit a TextMate grammar (.tmLanguage.json)
xo version                                                   # print the Axon and LLVM versions
```

### Running and building

`xo run` compiles a program in memory and runs it. `xo build` writes an executable to
`./<name>`, or to `-o <out>`, which it links with `CC` (the compiler that built `xo` if that is
not set). Both use the same compiler, so a program does the same either way. All commands print errors as `xo check`
does, and exit 1 if there are any.

The statements at the top of the file are the program. Nothing is printed by itself: output
goes through `io.print(x)` of `/ std/io`. A `^` at the top level gives the exit status: 0
without a value, an integer as itself (its low 8 bits), and 1 for a value of another type.

A program ends with a trap when an integer is divided by zero (or its type's minimum by
`-1`), and when a list index is out of bounds. Shift counts are masked to the width of the
number, casts from floats to integers stop at the ends of the integer type, and `!=` is true
for NaN. Runaway recursion ends with `axon runtime: stack overflow` and status 1.

### Changing a program while it runs

`xo run --watch` watches the file and the modules it imports. When you save one, it compiles
the functions that changed and puts them in the place of the old ones. Variables keep their
values, and a call that is still running finishes with the old code:

```
$ xo run --watch examples/hotswap.xo
[watch] gen 0: watching 1 file(s), 4 function(s) (cache 0 hit / 4 miss, 13.3 ms)
v1 tick=0
v1 tick=1
[watch] gen 1: swapped 1 (step), added 0, unchanged 3, cache 0 hit / 1 miss (8.6 ms)
v2 tick=2
```

If the new code has an error, that is printed and the old code goes on. The code at the top
level is already running, so a change to it needs a restart. A server made with `http.serve` can be changed this way too.

### Measuring

`-p` (or `--profile`) with `xo run` or `xo build` prints to `stderr` how long each stage took,
and for `xo run` also what was allocated. `xo bench` compiles once, runs the program normally
once, warms up, and then runs it in batches with its output muted. It reports `min`, `median`,
`mean`, `p95`, `max`, `runs/s`, the compile time, and the allocations of one run. `-n <N>` sets
the number of runs. `--json` prints one line of JSON, to `stderr` with `-p` and to `stdout` with
`xo bench`, where it mutes that first run too. Use the release binary (`build/xo`) for this, not
the one with sanitizers (`build/debug/xo`).

### Memory limit

`xo run` and `xo bench` stop a program that uses more than half of the available memory, as
Linux or its cgroup reports it, with a floor of 256 MiB where there is that much. Another limit
comes from `--mem-limit <limit>` or else `AXON_MEM_LIMIT`: `512M`, `2G`, `50%`, or `0`, `off`, or
`unlimited` for none. Executables made by `xo build` have no limit unless `AXON_MEM_LIMIT` is set.
With glibc, a program keeps memory it has freed for its next large lists: up to 256 MiB in the
main thread, and about 64 MiB in each worker thread that had some. The limit counts only what is
in use.

### Formatting and editors

`xo fmt` lays out `.xo` files the one way there is (`src/fmt/fmt.h` has the
rules), and prints the names of those it changed. There are no settings. It
keeps your line breaks: it never splits a long line and never joins short ones.
Without arguments it formats every `.xo` file in the current folder and below,
except in folders whose names start with `.` and behind links. `--check` changes
nothing, prints the files that are not formatted, and exits 1 if there are any.
A file with a syntax error is left alone, and so is one where the result would
not be the same program, which `xo fmt` checks before it writes.

`xo lsp` is a language server: an editor starts it and talks to it with the Language Server
Protocol over standard input and output. It does four things:

- It shows errors while you type, those that `xo check` finds and those about tasks.
- It says what a name is when you point at it: the type of a variable, the types a function is
  called with, the comment above it.
- It goes to where a name is made, also in another file or in `std`.
- It formats the file, as `xo fmt` does.

The types in a function come from its calls, so a module is checked as part of the programs in
the open folder that import it, up to 8 of them. If there are none it is checked alone, without
errors about types that only a call can give. Text that is not saved yet counts, in every open
file. Nothing of the program runs.

[`editors/vscode`](editors/vscode) is an extension for Grok Build, Cursor, and VS Code, with
colors and all of the above. It is not in their marketplaces yet. With Node installed, and after
`make`:

```sh
cd editors/vscode
npm install && npm run package
grok-build --install-extension axon.vsix     # or `cursor`, or `code`
```

If `xo` is not on your `PATH`, set `axon.path` in the editor to where it is. `npm test` tries the
extension in the editor you have.

Grok Build in the terminal can see the errors in what it writes, too. This needs `xo` on your
`PATH`:

```sh
grok plugin install csfh/axon#editors/grok --trust
```

Any other editor that can start a language server can use it: the command is `xo lsp`, for files
that end in `.xo`.

`xo syntax` prints a TextMate grammar (`source.axon`) made from the tables of the lexer
(`src/syntax/spec.h`), for VS Code, Cursor, Shiki, JetBrains, Sublime Text, and GitHub
Linguist. `-o axon.tmLanguage.json` writes it to a file.

### Looking inside

`xo lex`, `xo parse`, `xo check`, `xo ir`, and `xo llvm` print what each stage of the compiler
made of a program: the tokens, the syntax tree, each function with the types found for it, the
typed IR (the format is described in `src/ir/ir.h`), and the LLVM IR before optimization.
`xo hash` prints the content hash of each function, by which the [cache](#compile-cache) knows
it.

### Environment variables

| Variable | Sets |
| --- | --- |
| `AXON_CACHE_DIR` | where the cache is (`$XDG_CACHE_HOME/axon` or `$HOME/.cache/axon` if not set) |
| `AXON_NO_CACHE=1` | no cache, as with `--no-cache` |
| `AXON_MEM_LIMIT` | the memory limit, see above |
| `AXON_STD_DIR` | a folder to read the standard library from, in place of the one in the compiler |
| `AXON_RUNTIME_OBJ` | the `axon_rt.o` that `xo build` links |
| `AXON_LIBCLANG` | the libclang that reads C headers |
| `CC` | what `xo build` links with |

## The language

The full grammar is in [`NORTHSTAR.md`](NORTHSTAR.md#grammar). Newlines end statements, `;`
starts a comment, and the first sign of a line says what the line does:

| Sign | Does | Sign | Does |
| --- | --- | --- | --- |
| `$` | binds a name for good | `^` | returns a value |
| `~` | binds a name that can change, or changes it | `!` | returns an error |
| `#` | binds a constant | `<` `>` | leaves a loop, or goes on with its next round |
| `%` | makes a shape | `&` | runs a block that stops at the first error |
| `@` | adds members to a shape | `+` | starts a task |
| `?` `:` | if, and else | `-` | waits for a task |
| `*` | loops | `/` | imports a module |
| `\|` | matches a value | `\` | exports names |

`|` is true and `_` is false.

There are integers (`i8` to `i64`, `ui8` to `ui64`, and `byte`, which is `ui8`), floats (`f32`,
`f64`), `bool`, `str`, `bytes`, `locator`, `duration`, lists, tuples, maps, objects, shapes,
functions, and tasks. A function that may give nothing returns an `option(T)`, one that may
fail a `result(Ok, Err)`, and one that returns different shapes a union of them. Not supported
yet are ranges as values, and arithmetic and ordering with lists.

### Functions

- `^ value` returns. In a function, mixing valued `^ expr` with a bare `^` or
  falling off the end produces `option(T)` (or `result(option(T), Err)` when
  combined with `!`); values print as `some(v)` or `none`, match via `|` with
  both `$ v { ... }` and `: { ... }` arms, and support structural `==`/`!=`.
  At the top level, `^` sets the exit status instead.
- A return type is inferred from the `^` values using a simple fixpoint
  pass. The first concrete `^` sets the type and every other `^` must
  match it, except that different shapes make a union. Untagged literals
  adopt that type (integers defaulting to `i64` if no concrete `^` decides
  it). If a function's return type still cannot be determined after the fixpoint settles (for example
  `^ f()`), it is reported once as "cannot infer" and gets an error type
  so callers do not cascade.
- A function uses the names around it themselves, not copies: it sees what a
  `~` name is now, and `~` in the function changes it for everyone. This also
  holds for parameters, for functions in functions, and after the function
  around it has returned. Each round of a loop has its own names.

  ```
  ~ count = 0
  $ add = (n) {
    ~ count = count + n
  }
  add(2)
  add(3)
  io.print(count)    ; 5
  ```

  A task keeps the values from when it started (see [Tasks](#tasks)). A function that
  is kept in a name which that function also uses is only freed when the program ends.
- A function is a value, with all that it uses from outside: it can be returned, kept
  in a field, list, map or tuple, and used by another function. It can be
  called with arguments of several types, unless different functions share its
  place, as in `[f, g]`: these take arguments of one type, which is found from
  their calls, and return one type. So do the functions that a recursion wraps
  turn by turn.
- A value of type unit cannot be bound or passed.

### Names

- A name is bound before it is used. Function bodies may call each other
  in any order, so recursion and mutual recursion work, but the code
  around a function sees it only from its binding on: `$ a = b()` before
  `$ b = ...` is "used before its definition", and an inner block that
  ends before the binding may use the name for its own.
- Nothing is shadowed. Within one function, parameters included, `$` or
  `#` on a name already bound there is an error, in an inner block too,
  and `~` on it reassigns it (only a `~` binding or a parameter, and only
  with a value of the same type). In a function, `~` on an outer name that it can see
  changes that one, and is an error if that one is a `$`. `$` on it makes a name of the
  function's own; on an outer function or constant it is an error. A parameter may
  reuse any name.
- `#` binds a compile-time constant: a `SCREAMING_SNAKE_CASE` name and a
  value made of literals, other constants, function literals, operators,
  and casts.
- A name that nothing uses is a compile error: a value, a function, a constant, a
  module, a loop variable, and what a match or a tuple gives. So is a value that is
  only ever replaced (`src/types/scope/unused.c`). Parameters may stay unused, since
  callers decide how many there are, and what a module exports counts as used. `_`
  stands where a name must be and nobody needs it:

  ```
  * _: 1..3 { ... }              ; three times
  * (name, _): pairs { ... }
  | find(x) {
    $ _ { ... }                  ; there is one, whichever it is
    : { ... }
  }
  & _ = { ... }                  ; stops at an error, and the program goes on
  - _ = task                     ; waits, and ignores what it gives
  ```

### Numbers and durations

- An untagged literal adopts the type of the other operand, the matched
  value, the `~` target, or the return type, and must fit it: with `n` an
  `i8`, `n + 1` is fine and `n + 200` is not. A minus directly on the literal
  is part of its value (`n + -128` fits); one further out negates at run time
  (`-(128)` does not). Next to a float, every literal becomes one: with `x` an
  `f32`, `x * 2` and `x * 0.1` are fine, and so is `2.5 + 1`. An integer that
  the float has no exact value for is an error (`x + 16777217`). A literal with
  a decimal point never becomes an integer. Variables adopt nothing, two
  explicit widths never mix, and a width tag carries the sign (`<i32> -32`,
  not `-<i32> 32`).
- `duration` (`us`, `ms`, `s`, `m`, `h`, e.g. `100us`, `5010ms`, `5s`, `2m`,
  `1h`, `0x10s`) is an `i64` nanosecond count supporting `+`, `-`, unary `-`,
  equality, ordering, `match`, `#` constants, map keys, and shape fields,
  printing with the largest exact unit (`0s`, `5010ms`, `5s`, `2m`, `1h`, or
  `ns` with a leading `-` when negative). Durations never mix with integers.

### Text and bytes

- Strings (`str`) are immutable `{ ptr, i64 len, ptr owner }` UTF-8 fat slices,
  where `len` is the byte length. `owner` is `NULL` for static constant-pool
  literals and region-allocated strings, and points to an `axon_rc_alloc` payload
  for RC-allocated strings (and slices sharing an RC source), so
  `axon_rc_retain`/`axon_rc_release` are no-ops on `NULL`. Pure `'...'` strings
  keep raw bytes and never interpolate; rich `"..."` strings decode `\n`, `\t`,
  `\r`, `\\`, `\"`, `\{`, `\}`, and `\xHH`/`\XHH`, and split unescaped `{expr}`
  holes in a later pass. Hole expressions may be any printable type (integers,
  floats, `bool`, `str`, shapes, lists, tuples, maps) and format identically to
  `io.print(x)`. A float is written with the fewest digits that read back as the same float
  (`0.1`, `0.3333333333333333`, `1e+23`), a whole one in full up to 17 digits, or 9 for `f32`.
  Strings support `==`, `!=`, `===`, `!==` (byte-wise via
  `axon_str_eq`), unsigned byte-wise lexicographic `<`, `<=`, `>`, `>=` (via
  `axon_str_cmp`), `+` concatenation on two `str` values (no implicit
  conversion; a sum of several, also with interpolated ones, is built as one
  string, and one that grows as in `~ s = s + x` is continued in place, so that
  takes time for `x` only), `s.len` (`i64`), bounds-checked byte indexing `s[i]` (`ui8` /
  `byte`, trapping on negative or out-of-range indices; `~ s[i] = v` is
  rejected because strings are immutable), `* b: s { ... }` byte iteration,
  `match` with `:` default, `#` constants (literals only), and shape fields.
- `bytes` (`b'...'` pure, `b"..."` rich with escapes and `{expr}`
  interpolation) and `locator` (`p'...'` pure, `p"..."` rich) share the
  `{ ptr, i64 len, ptr owner }` fat-slice representation and region/RC rules of
  `str`. Both support `.len`, byte-wise `==`/`!=`/`===`/`!==`, unsigned
  byte-wise `<`/`<=`/`>`/`>=`, `match`, `#` constants, map keys, and shape
  fields, printing as `b"..."` and `p"..."` with `"`, `\`, and non-printable
  bytes escaped as `\xHH`. `bytes` additionally supports `+` concatenation,
  bounds-checked byte indexing `b[i] -> ui8` (immutable), and `* x: b` byte
  iteration. Neither converts implicitly to or from `str`.

### Lists, tuples, and loops

- Lists (`[T]`) are primitive reference-semantic heap objects (`axon_list_t`:
  `{ data, len, cap, owner, region }`). Binding, assignment, passing,
  returning, and storing in a shape field copy the reference; copying a shape
  that holds a list shares that list. Because lists are primitive, binding a
  list with `$` makes both the binding and its elements immutable (`~ xs[i] = v`
  and `~ xs[] = v` require `~` or a parameter). Empty `[]` adopts its element
  type from context (other operand, `~` target, return type, shape field, or
  outer list literal), and `~ xs = []` from the value that is appended to it
  first (`~ xs[] = v`). `xs.len` returns `i64`. `xs[i]` and `~ xs[i] = v` check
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
- Inclusive integer ranges (`a..b`) are valid only as `for-in` iterables;
  descending ranges iterate zero times, and iteration guards against overflow
  at the integer type's maximum (`cur < end` before incrementing).
- `for-in` (`* x: iterable { ... }`) binds `x` immutably in the loop body
  scope (no shadowing). Over a list, length is re-read on each check so appends
  during the loop are visible. `<`, `>`, and `^` exit the body scope (and its
  per-iteration region) cleanly.

### Shapes and objects

- Named shapes (`% name { ... }`) are file-scope stack value types (copied on
  binding, assignment, argument passing, and return; no heap allocation). `@`
  blocks add members in any order relative to `%`. A shape body holds
  single-item `$`/`~`/`#` bindings; function-literal members are methods and
  all other members are fields. Field defaults must be compile-time constants,
  and cannot be functions yet. Fields with no default are required in
  `name{ ... }` literals, and their types are fixed for the whole program (from default, first literal/use, or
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
- Open shapes (`% name(a, b) { ... }`) list the fields that have no one type.
  Each combination of types that literals give them makes a version of the
  shape, named after them (`box(i64)`, `box([str])`), whose methods and
  invariants are specialized and checked on their own; the fields that are not
  listed keep one type for the whole program. Versions are different types: they
  cannot be mixed in a list, a variable, or a return, and a `% name` match arm
  matches the one that the value can be. An open field left to its default has
  the type of the default.

  ```
  % box(v) {
    $ v
  }
  @ box {
    $ then = (f) {
      ^ box{ v: f(.v) }
    }
  }
  box{ v: 2 }.then((x) {
    ^ "{x}"
  })                             ; box{ v: "2" }
  ```
- A shape can always be printed. What is in it and has no text of its own is
  named: `button{ label: "ok", press: function }`. Alone, a function cannot be
  printed.
- Anonymous `{ k: v }` objects are structural stack value types with the same
  copy semantics as named shapes. Field order does not affect the type: fields
  are sorted byte-wise for layout and printing (`{ a: 1, b: "x" }`, `{}` for
  empty), and every field is mutable (`~`). They support field access/writes,
  structural equality, match value arms, and `#` constants, and have no methods
  or invariants.

### Errors and effect blocks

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
  It has nobody to give a value to, so `^ x` in it is a compile error, and `^`
  alone ends it.
- An error that nothing looks at is a compile error: a call that can fail cannot
  be a statement on its own outside an effect block. `$ _ = f()` ignores what
  `f` gives, whatever it is. In an effect block it still stops at an error, as
  every `$` does. A `none` may always be ignored, and a spawned task that nobody
  joins still reports its error when the program ends.

  ```
  fs.remove("old.tmp")          ; error: this can fail, and nothing looks at the error
  & { fs.remove("old.tmp") }    ; an error ends the program, or the function around it
  $ _ = fs.remove("old.tmp")    ; fine if it was not there
  ```

### Tasks

- `+` spawn and `-` join tasks run concurrently on a lazy pthread worker pool
  (`min(online CPUs, 16)`, bounded queue with inline helping to avoid deadlock):
  - Spawn forms: `+ name = { ... }`, `+ name = () { ... }`,
    `+ name = () [caps] { ... }`, `+ name = f(args)` / `+ name = obj.m(args)`,
    and their unbound forms (`+ { ... }`, `+ f(args)`, etc.). Call-body
    arguments are evaluated in order in the spawner before spawning. A task has
    the values from when it started, and cannot change a name from outside; optional `[caps]`
    checks that the names are visible, but the task can use others, too; all task captures and call arguments
    are placed on the RC heap. `^` and `!` inside a task body end that task.
  - Lists and maps: a task cannot change those it gets from outside, directly or through
    what it calls, because others may use them at the same time. That is a compile error;
    `std/sync` holds what tasks change together. A task may change what it makes itself, and
    what is made in the call that starts it (`+ f([1, 2])`). It keeps lists and maps as they
    were when it started, as it does with numbers: where they may change while it can still
    run, it gets a copy (`src/ir/tasks/`).

    ```
    $ add = (xs, x) {
      ~ xs[] = x
    }
    $ first = (xs) {
      ^ xs[0]
    }
    ~ xs = [1, 2]
    + h = first(xs)
    ~ xs[0] = 5     ; the task still has the 1
    + add(xs, 3)    ; error: a task cannot change 'xs', because others may use it ...
    ```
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
    is always an error boundary. As in an unbound `&`, `^ x` in `- { ... }` is a
    compile error. Joining the same handle twice is a static error
    on a straight-line path and a runtime fatal (`axon runtime: task joined twice`)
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

### Compile errors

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

### Modules

`/` imports a module and binds the last part of its path: `/ std/io` binds `io`, and `/ ./math`
binds `math`. A path that starts with `.` is a file next to this one, `<path>.xo`, or a folder,
whose `.xo` files then make one module together. Only the names that a module exports with
`\ name` or `\ a, b` can be seen from outside, as `mod.name` or `mod.shape{ ... }`. `/ runtime` is for the standard library alone.

## Standard library

The modules come with the compiler and are built into it.

| Module | For |
| --- | --- |
| [`std/io`](#stdio-stdos-and-stdfs) | printing, and reading stdin |
| [`std/os`](#stdio-stdos-and-stdfs) | arguments, environment, other programs |
| [`std/fs`](#stdio-stdos-and-stdfs) | files, folders, and paths |
| [`std/cli`](#stdcli) | the options a program is started with |
| [`std/time`](#stdtime) | dates and times, the clock, and sleeping |
| [`std/str`](#stdstr) | text and bytes |
| [`std/list`](#stdlist-and-stdcollection), [`std/collection`](#stdlist-and-stdcollection) | lists, and methods on them that can be chained |
| [`std/collections/map`](#stdcollectionsmap) | hash maps |
| [`std/math`](#stdmath) | math functions |
| [`std/random`](#stdrandom) | random numbers, choices, and secrets |
| [`std/hash`](#stdhash) | checksums, signatures, and passwords |
| [`std/encode`](#stdencode) | base64, hex, and parts of URLs |
| [`std/json`](#stdjson) | reading and writing JSON |
| [`std/regex`](#stdregex) | regular expressions |
| [`std/net`](#stdnet) | TCP connections |
| [`std/http`](#stdhttp) | asking web servers, and being one |
| [`std/html`](#stdhtml) | text in HTML pages, and pages with places to fill |
| [`std/sync`](#stdsync) | what several tasks change |
| [`std/c`](#c-libraries) | what C headers do not tell |

What can fail gives a `result`, so its error has to be looked at.

### `std/io`, `std/os`, and `std/fs`

- `std/io`: `print` writes any value and a newline, `write` and `write_range` text without one,
  and `eprint` to stderr. `read` and `read_lines` read stdin. `hold` and `held` collect what a
  task writes. `is_stdin_tty` and `is_stdout_tty` tell whether a terminal is there.
- `std/os`: `args`, `env`, `run` (another program), and `limit_threads`.
- `std/fs`: `read`, `read_upto`, `map`, `list`, `kind`, `stat`, and `real` look at files, and
  `write`, `append`, `make_dir`, `rename`, `copy`, `remove`, and `remove_all` change them.
  `join`, `name`, `stem`, `extension`, and `parent` work on paths as text: those of
  `photos/cat.jpg` are `cat.jpg`, `cat`, `.jpg`, and `photos`.

### `std/cli`

`parse` takes the help text of a program as a list of lines, and finds the options in it:

```
$ opts = cli.parse([
  "resize - makes pictures smaller",
  "",
  "  -w, --width=NUMBER  new width in pixels [default: 800]",
  "  -v, --verbose       say what is done"
])
* file: opts.rest {
  io.print("{file} gets {opts.number('width')} wide")
}
```

`has("verbose")` tells whether an option was given. `text` gives its value and `number` the same
as an `i64`, where the program ends if there is neither a value nor a default. `get` gives an
option instead, `all` every value of one that was given more than once, and `rest` is what is not
an option. `--help` prints the text. A mistake ends the program with exit code 2 and a message
such as `unknown option --widht, did you mean --width?`. The start of
[`std/cli.xo`](std/cli.xo) says how the lines are read.

### `std/time`

`now` gives the current moment in the local time zone and `utc` in UTC. `date(2027, 1, 15)` is
midnight of that day, `from_unix` takes seconds since 1970, and `parse` reads `2027-01-15`,
`2027-01-15 09:30`, or `2027-01-15T09:30:00Z` and gives a result. A moment has `year`, `month`,
`day`, `hour`, `minute`, `second`, `nanosecond`, `weekday` (Monday is 1), and `offset`, the
seconds its clock is ahead of UTC. `add` takes a duration, while `add_days` and `add_months` stay
at the same time of the day, also when clocks change, and in the month: January 31 and a month is
the last day of February. `since` gives the duration between two moments, and `unix` seconds
since 1970:

```
$ now = time.now()
io.print(now.format("yyyy-MM-dd HH:mm"))         ; 2026-12-31 17:30
io.print(now.add_days(7).format("d MMMM yyyy"))  ; 7 January 2027
now.since(time.date(2026, 12, 31)) > 12h         ; whether it is afternoon
```

The comment at `format` in [`std/time.xo`](std/time.xo) lists the letters of a pattern. Names are
in English. A list of moments sorts by time, but `==` also compares the offset.

`now_ms` and `now_ns` read a clock that only goes forward, to tell how long something takes, and
`sleep_ms` waits.

### `std/str`

`from`, `len`, `is_empty`, `cat`, `contains`, `starts_with`, `ends_with`, `get`, `slice`,
`trim`, `to_lower`, `to_upper`, `split`, `replace`, `join`, `repeat`, `parse_int`,
`parse_float`, `find`, `find_byte`, `find_last_byte`, `count_byte`, `cut`, `of_byte`, and
`decode`. All but `from` take text only, no lists.

What searches, cuts, or joins (`len`, `is_empty`, `cat`, `contains`, `starts_with`,
`ends_with`, `get`, `slice`, `trim`, `split`, `replace`, `join`, `find`, `find_byte`,
`find_last_byte`, `count_byte`, `cut`) takes `str` or `bytes`, but not both at once, and
gives what it got. The others are for `str`. A byte (for `find_byte`, `find_last_byte`,
`count_byte`, and `of_byte`) is a `ui8`, as `s[i]` gives it, or a plain number up to 255.
A `slice` of a `str` may not cut a character in
two, one of `bytes` may start and end anywhere. Contracts may call `contains`,
`starts_with`, `ends_with`, `find`, `cut`, and `trim`.

### `std/list` and `std/collection`

`std/list` exports `len`, `is_empty`, `get`, `contains`, and `sort` for lists
of any element type. They leave the list they are given as it is.

`std/collection` has the rest, as methods that can be chained.
`collection.from(xs)` wraps a list in a collection with `len`, `is_empty`,
`get`, `first`, `last`, `contains`, `map`, `filter`, `reduce`, `sort`,
`sort_by`, and `reverse`, and `.items` is the list
inside. `sort` orders everything that `==` compares: tuples and shapes by the
first field that differs, lists by the first element that does, `_` before `|`,
`none` before any value, and NaN last (`src/llvmgen/order.c`). It sorts numbers
and durations with a radix sort in the runtime (`runtime/axon_sort.c`), texts by
eight bytes at a time (`runtime/axon_order.c`), and everything else, like
`sort_by`, with a merge sort. All of them are stable, and `get` returns an option
instead of trapping. An argument that does not fit is reported at the call (`src/types/check/stdlist.c`):

```
$ pairs = [(2, 'b'), (1, 'a')]
list.sort(pairs)               ; [(1, "a"), (2, "b")]
collection.from([5, 3, 8]).filter((x) {
  ^ x > 4
}).sort_by((a, b) {
  ^ a > b                      ; whether a must come before b
}).map((x) {
  ^ "#{x}"
}).items                       ; ["#8", "#5"]
collection.from([1, 2, 3]).reduce(0, (acc, x) {   ; 6
  ^ acc + x
})
```

### `std/collections/map`

Hash maps (`/ std/collections/map`) are standard-library reference-semantic
heap objects (`axon_map_t`: compact insertion-ordered entry table plus a
power-of-two open-addressed index table hashed by kind and value;
there is no map-literal syntax, keeping `{ k: v }` reserved for objects). The
compiler makes the code that finds, puts, and removes entries for each map type
(`src/llvmgen/emit/map_table.c`); the runtime makes room.
Because maps are standard-library types rather than primitive types, `$ m`
only prevents reassigning `m` itself (`~ m = other` requires `~ m`), and
mutating methods (`put`, `remove`, `seed`) are allowed through `$`.
`$ m = map.make()` specializes per call site from key/value operations in the checker's fixpoint
pass (an untouched empty map settles to `map(i64, i64)`), and
`map.from_indexed(xs)` keys a list by `i64` index. Valid keys are integers,
`bool`, `str`, `bytes`, `locator`, `duration`, tuples of valid keys, and unions of
valid keys (mixed keys such as `1` and `'1'` on one map widen `K` automatically and stay distinct).
Methods: `m.put(k, v)` (fluent, returns `m`), `m.get(k)` -> `option(V)`,
`m.remove(k)` -> `option(V)`, `m.has(k)` -> `bool`, `m.len()` -> `i64`,
`m.is_empty()` -> `bool`, `m.seed(k0, k1)` -> `result(map(K, V), str)`
(`ok(m)` when empty, `err("cannot reseed non-empty map")` otherwise; see below),
`m.keys()` -> `[K]`, `m.values()` -> `[V]`, `m.entries()` / `m.to_list()` ->
`[(K, V)]`, `m.hash_key(k)` -> `ui64`, and `m.bucket_index(k)` -> `i64`.
Maps allocate in the enclosing region when non-escaping without RC elements
and promote to RC otherwise, print/interpolate in deterministic insertion
order (`map{}` / `map{ "a": 1, "b": 2 }`), and support order-independent
structural `==`/`!=`/`===`/`!==` when `V` is comparable.
Keys are hashed with a few multiplications (after wyhash), which is fast, but
lets anyone who picks the keys pick ones that collide and make the map slow. A
map that stores keys from strangers should call `m.seed(k0, k1)` first, in a `&` block, with
secret random numbers: from then on it uses SipHash-2-4 with those, which is
slower. Only `hash_key` and `bucket_index` give other values for it.

### `std/math`

`min`, `max`, `clamp`, `abs`, and `sign` for numbers of any type. For floats, `floor`, `ceil`,
`round`, `trunc`, `sqrt`, `cbrt`, `pow`, `exp`, `log`, `log2`, `log10`, `hypot`, `sin`, `cos`,
`tan`, `asin`, `acos`, `atan`, `atan2`, `rem`, and `is_nan`, and the constants `PI`, `E`, `INF`,
and `NAN`.

### `std/random`

`int(1, 6)` gives a number from 1 to 6, `float` one from 0 up to 1, and `chance(0.25)` is true
one time in four. `pick` gives an element of a list as an option, `shuffle` a new list in another
order, and `sample(xs, 3)` three elements. `from(42)` makes a generator with the same six as
methods, which gives the same on every run:

```
random.pick(["red", "green", "blue"])       ; some("green")
$ game = random.from(42)
io.print([game.int(1, 6), game.int(1, 6)])  ; the same two on every run
```

`token(32)` gives letters and digits, and `uuid` an id. Only these two come from the system and
are safe for secrets. The others are SplitMix64 (`runtime/axon_random.c`).

### `std/hash`

`sha256` and `sha512` give a checksum in hex, and `hmac(key, message)` a signature with SHA-256.
`same(a, b)` compares two secrets and gives nothing away by the time it takes. `password` makes
the text to store for a password, and `check_password` tells whether one is right:

```
$ stored = hash.password("hunter2")          ; $argon2id$v=19$m=19456,t=2,p=1$..
hash.check_password("hunter2", stored)       ; |
& {
  $ data = fs.map("large.iso")               ; does not copy the file
  io.print(hash.sha256(data))
}
```

Passwords use Argon2id with 19 MiB and two passes, in the usual form that other programs read
too. All of it is in the runtime (`runtime/hash/`), and nothing has to be installed.

### `std/encode`

`base64`, `base64url` (for links and file names), and `hex` turn data into text, and `url` makes
`a b&c` into `a%20b%26c`. `from_base64`, `from_hex`, and `from_url` go back, and give a result as
the text may be wrong. Both modules take `str` and `bytes`; what is read back is a `str` that may
hold any bytes, as with `fs.read`.

### `std/json`

`parse`, `write`, and `pretty`. What `parse` returns is read with
`get`, `at`, `str`, `int`, `float`, `bool`, `items`, `fields`, `has`, `len`, and
`kind`; `get` and `at` never fail, and a field that is missing is an error where
a value is taken out. `write` takes any value without functions, tasks, results,
and `bytes` in it: shapes, objects, and maps with `str` keys become objects, `none`
becomes `null`, and a duration becomes a string:

```
& user = {
  $ v = json.parse(text)
  $ name = v.get("name").str()
  $ city = v.get("address").get("city").str()   ; err("'address' is missing")
  ^ { name: name, city: city }
}
json.write({ name: "Ann", tags: ["a", "b"] })   ; {"name":"Ann","tags":["a","b"]}
```

The compiler makes the code that writes a type, as it does for `io.print`
(`src/llvmgen/print/fmt.c`), and the parser is in `runtime/json/`.

### `std/regex`

`compile`, `names`, `has`, `find`, `find_all`, `lines`, `replace`, `template`, `fill`, and
`escape`, in the syntax of Perl. Searching takes time linear in the text, unless a pattern has
look-around, an atomic group, or a backreference. Many tasks may use one regex at the same time.
A match is a list of where it starts and ends in the text, and then the same for each group:

```
| regex.compile('(?<key>\w+)=(\d+)', '') {
  $ re {
    io.print(regex.replace(re, 'a=1 b=2', '$2=${key}'))   ; 1=a 2=b
  }
  ! e {
    io.eprint(e)
  }
}
```

The top of [`std/regex.xo`](std/regex.xo) lists the flags.

### `std/net`

TCP connections: `connect` gives one, and `listen` a server whose
`accept` waits for the next. A connection has `read`, `read_line`, `write`,
`timeout`, `address`, and `close`, and closes by itself when nothing uses it
anymore. Reading gives an option that is `none` when the other side has finished,
which ends an `&` block:

```
$ echo = (conn) {
  & {
    * {
      $ line = conn.read_line()
      conn.write("you said {line}\n")
    }
  }
}
& {
  $ server = net.listen("localhost:9000")
  * {
    $ conn = server.accept()
    + echo(conn)
  }
}
```

Waiting blocks a thread, so at most as many tasks as there are threads can wait
for connections at once (`runtime/net/`).

### `std/http`

To ask a web server, `get` and `post` give a reply with `status`, `body`,
and `header(name)`; `request` makes one step by step, with `header`, `query`,
`body`, `timeout`, and `send`:

```
& name = {
  $ r = http.get("https://api.example.com/users/1")
  $ v = json.parse(r.body)
  $ name = v.get("name").str()
  ^ name
}
io.print(name)
$ asking = http.request("POST", "https://api.example.com/users").timeout(5s)
$ typed = asking.header("Content-Type", "application/json")
io.print(typed.body(json.write({ name: "Ann" })).send())
```

A status such as 404 is a normal reply, and an `err` means that there was none. A
request gives up after 30 seconds unless it says otherwise. GET and HEAD go where a
page was moved to, up to 10 times, and leave `Authorization` and `Cookie` out when
that is another server. Connections are kept for the next request
(`runtime/http/client.c`). For `https` the runtime loads the OpenSSL of the computer
(version 3 or 4) when a program first needs it, and always checks the certificate;
`SSL_CERT_FILE` names other authorities to trust (`runtime/http/tls.c`).

`http.serve` answers requests with what a function returns for each. A request has
`method`, `path`, `query(name)`, `header(name)`, and `body`:

```
& {
  http.serve("localhost:8080", (req) {
    ? req.path == "/hello" {
      ^ http.json({ hello: "world" })
    }
    ? req.path == "/" {
      ^ http.html("<h1>Hello</h1>")
    }
    ^ http.not_found()
  })
}
```

It only returns when it cannot listen, and the `&` block then ends the program with the
reason. Each request runs in a task, which starts when all of it has arrived: some threads
watch all connections together, and the one that gets a request answers it
(`runtime/http/server.c`), so clients that are slow or silent take none from the others.
There are as many of these as other tasks have (up to 16), and so many requests are
answered at once; more wait. `path` has `%20` and the like replaced, and never has `..` in
it. A body can have 10 MB and all headers 64 KB; connections are closed after 60 seconds
without a request. `xo run --watch` swaps the code of a server while it runs. It speaks
HTTP/1.1 without encryption, for which it needs a server such as Caddy in front.

For a website, `http.routes` makes that function. It says what answers which requests, and serves
files:

```
& {
  http.serve("localhost:8080", http.routes((r) {
    r.get("/users/:id", (req) {
      ^ http.html("<h1>User {html.escape(req.part('id'))}</h1>")
    })
    r.post("/login", (req) {
      | req.form("name") {
        $ name {
          ^ http.redirect("/").cookie("name", name, 720h)
        }
        : {
          ^ http.text("no name").status(400)
        }
      }
    })
    r.files("/", "public")
  }))
}
```

Besides `get` and `post` there are `put` and `delete`. In a path, `:id` stands for any one part,
which `req.part("id")` gives, and a `*` at the end for all that follows. Plain paths are tried
first and those with `*` last, the longer ones before the shorter. A path that is not there gets a
404, and one that is there for other methods only a 405. A path that cannot be one, or a folder
that is not there, ends the program when it starts.

An answer is a `text`, an `html`, a `json`, an `ok`, a `not_found`, or a `redirect`. `status`
gives it another status, `header` adds a header, `cookie(name, value, time)` sets a cookie, and
`drop_cookie(name)` deletes one. Scripts cannot read these cookies, and other sites cannot send
them along with what they post. `req.form(name)` is a field of a posted form (without files), and
`req.cookie(name)` a cookie. Both are none when there is none.

As the handler is a function, another one can do something around it:

```
$ logged = (handler) {
  ^ (req) {
    $ answer = handler(req)
    io.eprint("{req.method} {req.path} {answer.code}")
    ^ answer
  }
}
```

`r.files(path, folder)` serves a folder (`runtime/http/site.c`). Browsers ask each time whether
what they have is still the same. Names that start with a dot, such as `.git`, and links that lead
out of the folder are not served. Parts of files, which browsers want to jump in long videos, are
not supported.

### `std/html`

`html.escape(text)` makes text from users safe in a page, also inside of quotes, but not in
scripts. `html.fill(page, values)` puts values into a page for each `{{name}}`, always escaped:

```
& {
  $ page = fs.read("user.html") ; <h1>{{name}}</h1><ul>{{{posts}}}</ul>
  io.print(html.fill(page, { name: "Ann & Bob", posts: "<li>first</li>" }))
}
```

Three braces put HTML in as it is, for what the program made itself. There are no loops or
conditions in a page: write those in Axon. A name without a value stays on the page, so that it
is seen.

### `std/sync`

This holds what several tasks change, such as what a server counts. `sync.from(value)`
makes a sync value from a list, map, number, text, or shape. `use(f)` runs `f` on what is
inside while other tasks wait for their turn, and returns what `f` returns; `change(f)`
puts what `f` returns inside; and `get()` returns a copy:

```
$ visits = sync.from(0)
$ paths = sync.from([""])
& {
  http.serve("localhost:8080", (req) {
    $ visit = visits.change((n) {
      ^ n + 1
    })
    paths.use((xs) {
      ~ xs[] = req.path
    })
    ^ http.text("visit {visit}, paths: {paths.get()}")
  })
}
```

Lists and maps are copied on their way in and out, so nothing outside can still change
what is inside (`src/ir/tasks/sync.c`). A turn cannot start a task, wait for one, or use a
sync value, because tasks could then wait for each other forever: that is a compile error,
or ends the program where the compiler cannot see it (`runtime/axon_sync.c`).

## C libraries

A program can call any installed C library that has a header. `/ c/sqlite3` reads
`sqlite3.h` with libclang, so the types, the constants and the layout of the structs are
those that a C program would get. `examples/c/` has a list of notes in SQLite and a small
game with SDL.

```
/ std/io
/ c/sqlite3

~ db
? sqlite3.open('shop.db', &db) != sqlite3.OK {
  ! 'cannot open shop.db'
}
~ stmt
? sqlite3.prepare_v2(db, "select 'pear', 3", -1, &stmt, 0) != sqlite3.OK {
  ! 'bad query'
}
* sqlite3.step(stmt) == sqlite3.ROW {
  $ count = sqlite3.column_int(stmt, 1)
  | sqlite3.column_text(stmt, 0) {
    $ name {
      io.print("{name}: {count}")
    }
    : {}
  }
}
sqlite3.finalize(stmt)
sqlite3.close(db)
```

- **Header and library.** `/ c/SDL3/SDL` is the header `SDL3/SDL.h`. `pkg-config` tells
  where it is and which library goes with it, by the name of one of the parts; where a
  package has another name, put it first: `/ c/libjpeg/jpeglib`. `xo run` opens the library,
  and `xo build` links the program to it.
- **Names.** `sqlite3.close` is `sqlite3_close`, and `sqlite3.OK` is `SQLITE_OK`. The full
  name works too, and an exact name wins over a short one. Names that start with something
  else than the header does have no short one: `jpeglib.jpeg_std_error`.
- **Numbers** have the width they have in C: `int` is `i32`, `float` is `f32`. A written
  number and a constant of a header take the type that C wants, so `10` is fine for a
  `float`. Variables need a cast.
- **Text.** C gets a copy, which is gone after the call. In C a text ends at its first zero
  byte, so a text with one in it cannot be passed: the call can fail, as those of `std/fs`
  can. That is not so where the program shows that there is none: in a text written in the
  program, in one made of such texts and numbers, and in a name for one of them. So
  `sqlite3.open('shop.db', &db)` gives a status, and `sqlite3.open(path, &db)` a status or an
  error:

  ```
  & {
    $ status = sqlite3.open(path, &db)
    ? status != sqlite3.OK {
      ! "cannot open {path}"
    }
  }
  ```

  A `const char *` that a function returns is an option of a text: `none` for NULL.
- **Results that C writes.** `&db` passes a variable, as in C. `~ db` without a value makes
  one whose type the header tells. Reading it before a call has written it is a compile
  error. A name bound with `$` can be passed where the header says `const`.
- **Pointers** have the type of the header, so `stmt` in place of `db` is a compile error.
  `0` is NULL, also in `window == 0`. They can be kept, passed and compared, but not printed.
  One that a function returns is an option, `none` for NULL, so an effect block or a match
  takes it out: `$ keys = SDL.GetKeyboardState(0)`. Those that C writes with `&` or that are
  in a struct are not.
- **Behind a pointer.** `frame.width` reads a field and `keys[3]` an element. What can be read
  can also be written, unless the header says `const`. As with a list, the name then has to be
  bound with `~`: `~ frame.width = 640`, `~ pixels[i] = 0`. NULL stops the program with a
  message. A `void *` has no elements, because the header does not say what is there.
- **`const`** is part of the type of a pointer, and it stays: a `const Frame *` cannot be
  passed or stored where C may change what is there. The other way round is fine.
- **Structs** work as shapes do: `SDL.FRect{ x: 10, w: 50 }`, `~ box.x = box.x + step`, lists of
  them. A function can take and return them by value, as in `$ p = lib.scale(p0, 2)`, or
  behind a pointer. What a literal leaves out is zero. Of a union such as `SDL_Event`, every
  member can be read: `event.key.scancode`. Printed, a pointer in a struct is `pointer` or
  `NULL`, and arrays and unions are just `array` and `union`.
- **Functions** that C calls are ordinary ones, with a name or written in place. What they get
  and return is what the header says, and `^ 0` gives a number of the type that C wants, or
  NULL. They use outside names as everywhere, so a `void *` for data of your own, which most
  libraries pass along, can be 0:

  ```
  ~ found = ['']
  sqlite3.exec(db, 'select name from fruit', (user, n, values, names) {
    | c.text(values[0]) {
      $ name {
        ~ found[] = name
      }
      : {}
    }
    ^ 0
  }, 0, 0)
  ```

  A field of a struct takes one too: `~ handlers.stop = () { ... }`. C can call it until the
  program ends, because Axon never frees a function that C got, nor what it uses. The same
  function with the same outside names has one address, so a library can find it again to
  remove it. One that is made anew in each round of a long loop, with other names, takes more
  memory each time.
- **Lists and `bytes`** give C their elements. If C may change them, that counts as changing
  the list.
- **`std/c`** has what headers do not tell. `c.text(p)` is the text at a `char *`, which some
  functions return for you to free, and which structs have. `c.bytes(p, n)` is a copy of `n`
  bytes at a pointer. `c.using(p, free, use)` calls `use` with `p`, then `free`, and gives
  what `use` gave.

Axon never frees what a library made. With `c.using` that happens also when something fails in
between, where a `!` or an effect block would leave the function before it gets to the end:

```
$ finalize = (stmt) {
  sqlite3.finalize(stmt)
}

$ price = c.using(stmt, finalize, (stmt) {
  ? sqlite3.step(stmt) != sqlite3.ROW {
    ! 'not found'
  }
  ^ sqlite3.column_int(stmt, 0)
})
```

**What can go wrong.** Axon cannot see what C does with memory. These crash a program, or give
it wrong values, and nothing warns you:

- using a pointer after the library freed it, such as `db` after `sqlite3.close(db)`
- an index or a length that is too large: `keys[i]`, `c.bytes(p, n)`, or the length that
  goes with a list. A write with such an index, `~ pixels[i] = 0`, changes memory that
  belongs to something else, so the crash can come much later.
- a function that keeps a text or a `&x` after it returned. For `sqlite3.bind_text`, pass
  `sqlite3.TRANSIENT`, which makes SQLite copy the text.

**Tasks** cannot use a C pointer from outside, nor a struct with one in it. That is a compile
error. Keep it in `sync.from(db)`, and only use it inside `use` and `change`. Axon sees
pointers, but not what a library shares behind them: SDL, for one, wants most of its calls
from the main program. A task that gives C a function counts as calling it, so that function
cannot change what is outside the task. What Axon cannot see is a task whose call makes C run a
function that it got elsewhere. And a library that calls from a thread of its own, as those for
sound do, stops the program with a message.

**What does not work yet**, each a compile error where a program uses it:

- functions with any number of arguments such as `curl_easy_setopt`, functions that are only in
  the header, and macros that take arguments
- giving C a function that takes any number of arguments, or a struct without a pointer
- structs passed or returned by value, and functions that C calls, on anything but x86-64
- fields that are arrays or bit fields, and as a value a struct that is packed or has bit
  fields
- in a variable or a list, writing to a union or to a field in a part that has no name
- writing a struct as JSON that has a pointer, an array or a union in it

`xo verify` knows nothing of what C returns or changes, nor of what is behind a pointer or
in a union. In a program that gives C a function, every C call may change every list and map. A
contract cannot call C.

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

% range [? .lo <= .hi] {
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
writes, tasks (`+`/`-`), function values or variables from outside. Several clauses are checked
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
axon runtime: half.xo:3: postcondition of 'half' failed: ^ . < n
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
floats, comparing lists by content, calls of function values, values that a function
uses from outside, the clock, recursion without a contract, what a loop changes and no
invariant describes, what a call changes or returns and no contract states, what
is in a sync value, or a solver timeout (`--timeout`, 2000 ms by default). A task
body is proved with what the task got when it started, and joining it gives what
it returned: no other task can change that. A contract that is never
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
  both. A standard library function is reported, as `unknown`, only when it calls
  a function of yours whose contract is not proven for every value
  (`collection.from(xs).map(half)` with a precondition on `half`).
- A list holds at most 2^62 elements.
- Printing and sleeping change no value.

## How it works

A program goes through these stages:

1. **`lex`, `parse`:** source to syntax tree.
2. **`check`:** finds what each name means and the types. The top level is checked first, and
   each function when a call to it is found, once for each combination of argument types.
3. **`ir`:** turns each of those into a typed graph of basic blocks. Tasks get their copies
   of lists and maps here (`src/ir/tasks/`).
4. **`region`:** decides where values live, inlines small functions, and removes checks of
   bounds and of room that cannot fail.
5. **`verify`:** checks the IR itself for mistakes of the compiler.
6. **`llvmgen`:** LLVM IR, optimized with `default<O2>`, to an object for each function that
   the cache does not have. Functions are compiled on all processors at once.
7. `xo run` links the objects in memory, and `xo build` makes an executable of them and the
   runtime. On x86-64 Linux the first has a small linker of its own (`src/llvmgen/jit/link.c`),
   and LLVM's ORC JIT elsewhere.

Loading LLVM takes longer than most of the rest. So on x86-64 Linux a release build of `xo`
loads it when it has something to compile, and otherwise not at all: `check`, `fmt`, and `run`
with everything in the cache do without (`src/llvmgen/lazy/`).

Apart from libclang for C headers, the compiler needs no library but LLVM. Three languages gave
the ideas: Julia (a version of a function for the types it gets), Unison (code is known by its hash),
and Erlang (swap code while it runs). [`NORTHSTAR.md`](NORTHSTAR.md) has more on that.

### Bounds checks

Checks are left out where the compiler can show that they pass, or can check once before a loop:
in range loops and in `while` loops that count by one, for rows, for indexes like `i - 1` or
`(i + k) % n`, and for room when appending. Loops that walk down the columns of a list of lists
(`m[k][j]` with `k` in the inner loop) first note where the elements of each row are, if there
are at least 64 rows and 16 columns. That takes 8 bytes per row until the function returns.

### Memory

There is no garbage collector. Non-escaping lists and interpolated strings
live in the innermost enclosing scope's `axon_region_t` bump arena and are
freed in bulk on `region.exit`. Values that escape (returned, stored into
an outer scope or across a loop, passed to an escaping parameter, or
containers receiving RC-capable elements) promote to `axon_rc_alloc`. For
values that may be RC-owned, the compiler inserts explicit `retain`,
`release`, `release.slot`, and `clear.slot` IR instructions
(`src/ir/rc/rc.c`): producers yield 1 owned ref, and what is read from a
slot, field, or list is only borrowed until something keeps it. The last read
of a slot moves its ref out and clears the slot, returns transfer ownership to
the caller, overwrites release the old value, and scope exits release owned
RC slots (zeroed on entry and on release to prevent double-frees). Counts are
updated atomically only while threads of tasks run (`axon_rt_rc_mode`), so a program
without tasks does not pay for them. Memory for
these values comes from `runtime/axon_heap.c`, where each thread keeps what it
frees, since tasks often free what another thread allocated.

### Compile cache

`xo run`, `xo bench`, and `xo build` keep the object of each function, so only functions that
changed are compiled again. An object is known by the BLAKE3 hash of the function's IR, the
hashes of the functions it calls, and the compiler: its cache version, the versions of Axon and
of the LLVM it was built with, and the processor. File names, comments, formatting, the names of functions and variables, and
functions that have nothing to do with it make no difference. Functions that call each other in
a circle share a part of their hash, so a change to one compiles all of them again, and their
callers.

So that `default<O2>` can inline small functions, an object is compiled with the
bodies of those that it calls (up to 60 instructions each and 300 in all) as
`available_externally`: they are never emitted into it. Its hash covers theirs, so
a change to one of them compiles its callers again, as any change to a callee does.
Hot swap (`--watch`) leaves this out, since it can replace each function by itself.

Entries are in `$AXON_CACHE_DIR/v<version>/fn/<hh>/<64-hex>.o`, and what `xo verify` has proved in
`v<version>/verify/`. `xo cache stats` shows how many there are, with those of older versions as
`legacy`, and `xo cache clear` deletes both. With `-p`, `xo run` and `xo build` print
`cache <H> hit, <M> miss`. With `--json` these are `"cache_hits"` and `"cache_misses"`, with the
`"hash"` of the top level and `"cache_hit"`, which is true when nothing had to be compiled.

### Swapping code

Under `--watch` every call goes through a table with a place for each function and its argument
types. A reload compiles what changed, checks that all of it loads, and only then puts the new
addresses in the table (`src/llvmgen/hotswap/`). Old code stays in memory for calls that are
still running.

## Working on Axon

```sh
make             # release build: build/xo and build/runtime/axon_rt.o
make debug       # with ASan and UBSan: build/debug/xo
make test        # everything: unit tests, golden tests of each stage, and tests of the commands
make bench       # compare with C, Rust, Go, JavaScript, and Python
make bench-check # only build the benchmarks and compare what they print
make bench-http  # compare http.serve with the web servers of other languages
make clean       # remove build/
```

Release and debug builds have separate object files, so you can switch between them without a
clean. Tests and benchmarks use the C compiler that `make` chose. `make test` skips what needs `z3` when it is not there. With `just`, the same names work
(`just build` is `make`), `just bench` and `just bench-http` pass on their arguments, `just run
<args>` builds and runs `build/xo`, and `just rebuild` starts from scratch. What the benchmarks
measure is in [`benchmarks/README.md`](benchmarks/README.md).

```
src/cli/       the commands, and what they share (`pipeline`, `io`); `src/main.c` calls them
src/base/      arena allocator, strings, arrays, hash map, BLAKE3, timer
src/syntax/    lexer, parser, syntax tree, and the TextMate grammar
src/fmt/       `xo fmt`
src/lsp/       `xo lsp`
src/modules/   finds and loads modules, and holds the standard library
src/cheader/   reads the headers of C libraries, and opens the libraries
src/types/     `types/` (what types there are), `scope/` (what names mean), `check/` (types of expressions), and tables of the runtime calls that `std/` makes (`rtcall`, `mathfn`)
src/ir/        the typed IR: `lower/`, `tasks/`, `region/`, `rc/`, `bounds/`, `inline/`, `hash/`, and `verify/`
src/llvmgen/   IR to LLVM: `emit/`, `print/`, `jit/`, `hotswap/`, `lazy/`, and executables (`aot`)
src/smt/       `xo verify`
src/cache/     objects and proofs on disk
runtime/       what programs call as they run: memory, lists, maps, text, tasks, files, and `json/`, `net/`, `http/`, and `regex/`
std/           the standard library, in Axon
tests/         `unit/` (one file for each C file), `golden/` (programs and what each stage prints for them), and scripts that test the commands
examples/      small programs, `c/`, `radix/`, and `ripgrep/`
benchmarks/    the same programs in several languages, and what runs and compares them
docs/          how to write idiomatic Axon
www/           the website
NORTHSTAR.md   design direction and grammar
```

All compiler data is allocated from arenas (`src/base/arena.h`) and released
together, so there are no per-object frees. The exceptions are scratch
buffers that grow with `realloc()`: the driver's source read, the lexer's
tokens, and the parser's nodes and child lists. Each is copied into the
arena once, at its exact size, and freed before returning.

## License

Licensed under the [MIT License](LICENSE).
