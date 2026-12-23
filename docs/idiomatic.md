# Idiomatic xo

Conventions for writing clean, consistent xo code that matches the compiler,
the standard library, and the examples in this repository.

## Naming and casing

Use lowercase `snake_case` for variables, functions, methods, parameters,
modules, and `%` shapes. Sigils already tell the reader what kind of binding
something is, so capitalization carries no type meaning in xo.

```xo
% point {
  ~ x = 0
  ~ y = 0
}

$ make_point = (x, y) {
  ^ point{ x: x, y: y }
}
```

Use 2 spaces for indentation. Put each statement on its own line. Use `;` for
comments and keep them short and direct.

## Bindings: `$`, `~`, and `#`

Default to `$` for values that do not change. Reach for `~` only when you
reassign the variable or mutate a field or list element through it.

```xo
$ limit = 50
~ total = 0
* i: 0..limit {
  ~ total = total + i
}
```

Use `#` for compile-time constants that functions can read without capturing.
Avoid using `~` for something that is initialized once and never updated.

## Shapes and methods

Declare data with `%`, and attach behavior with `@`. Give fields sensible
defaults so callers can construct empty shapes with `name{}` when that makes
sense.

```xo
% point {
  ~ x = 0
  ~ y = 0
}

@ point {
  $ moved = (dx, dy) {
    ~ .x = .x + dx
    ~ .y = .y + dy
  }

  $ doubled = () {
    ~ .x = .x * 2
    ~ .y = .y * 2
  }
}

$ p = point{}.moved(3, 4).doubled()
```

A method with no `^` falls off the end and returns its receiver `.`, which
enables fluent chaining like `.moved(3, 4).doubled()`. If a method computes a
different value (an average, a label, a boolean check), return it with `^`.

## Control flow

Prefer early returns over nested `?` / `:` ladders. Flat guards keep the happy
path at the left margin.

```xo
$ letter = (avg) {
  ? avg >= 90.0 {
    ^ 'A'
  }
  ? avg >= 80.0 {
    ^ 'B'
  }
  ? avg >= 70.0 {
    ^ 'C'
  }
  ^ 'F'
}
```

Use `* x: a..b` or `* x: xs` instead of manual index counters whenever you
need every element or every value in a range. Remember that `a..b` is
inclusive, so list index loops run `0..xs.len - 1`.

```xo
~ sum = 0
* s: scores {
  ~ sum = sum + s
}
```

For value dispatch with several cases, use `|` instead of repeated `? ==`
checks. Boolean literals are `|` (true) and `_` (false).

Never leave dead statements after `^`, `<`, or `>`. The checker rejects
unreachable code.

## Types and casts

Let type inference do the work for parameters, locals, and return types.
Functions specialize on the concrete argument types at each call site, so a
single function like `add = (a, b) { ^ a + b }` handles `i64` and `f64`
without annotations.

There are no implicit numeric conversions. Convert explicitly with `<T> (expr)`.

```xo
$ avg = total / <f64> (scores.len)
```

For an empty list whose element type is not yet known from an append or
literal, seed it with a dummy element and clear it right away:

```xo
~ primes = [0]
~ primes = []
* i: 2..limit {
  ~ primes[] = i
}
```

## Strings and output

Use single quotes `'...'` for plain strings. Use double quotes `"..."` when
interpolating expressions with `{expr}`.

```xo
/ std/io
/ std/str

$ full = 'hello' + ', ' + 'xo'
io.print("{full} (bytes={full.len}, first={full[0]})")
io.print('apple' < 'banana')

$ parts = str.split(str.trim('  a,b,c  '), ',')
io.print(str.join(parts, ' | '))
io.print(str.replace(str.to_upper('hi xo'), 'XO', 'WORLD'))
```

`s.len` is the UTF-8 byte length, `s[i]` reads a `byte` (`ui8`) with bounds
checks, and `* b: s { ... }` iterates bytes. Use `str.get(s, i)` or
`str.slice(s, start, end)` when you want a `result` value instead of a bounds
trap, and `str.parse_int` / `str.parse_float` for strict whole-string parsing.

Interpolation holes must be single-line expressions. Bind multi-line values
(like a lambda passed to a helper) to a `$` variable first, then interpolate
the variable.

There is no free `print` function. Import `/ std/io` and call `io.print(x)`.
Top-level `^` sets the process exit code without printing (`unit` exits `0`,
integers exit with their value, anything else exits `1`).

## Closures and functions

Use closures when capturing a small value makes the code clearer. Captures
snapshot the outer binding by value at closure creation time, so later `~`
reassignments do not alter what the closure already captured.

```xo
$ make_adder = (n) {
  ^ (x) {
    ^ x + n
  }
}

$ add5 = make_adder(5)
$ out = add5(3)
```

Passing a closure or function directly to a helper keeps static specialization
and direct calls with no indirect dispatch overhead. Storing different
functions or closures of the same signature in a list, shape field, `~`
variable, or conditional branch erases them to `fn(...) -> R` automatically.

```xo
% handler {
  ~ name = ''
  ~ run
}

$ h = handler{ name: 'inc', run: (x) {
  ^ x + 1
} }
$ out = h.run(41)
```

## Modules

Import what you need at the top of the file with `/`. Each import binds its
last path segment (`/ std/io` binds `io`, `/ ./math` binds `math`). Export
only the public surface of a module with `\ name` or `\ a, b`.

```xo
/ std/io
/ std/time
/ ./helpers

\ run_job
```

Prefer keeping helper functions private to a module. Only export the names
callers should depend on.

## Hot-swap friendly loops

When writing long-running programs meant for `xo run --watch`, put evolving
logic in small helper functions and keep loop state in the outer loop or a
shape. Swapping a helper preserves the running state across reloads.

```xo
/ std/io
/ std/time

% counter {
  ~ tick = 0
  ~ total = 0
}

$ delta = (tick) {
  ^ 1
}

~ state = counter{}
* {
  $ step = delta(state.tick)
  ~ state.tick = state.tick + 1
  ~ state.total = state.total + step
  io.print("tick={state.tick} total={state.total}")
  time.sleep_ms(300)
}
```

Use `time.sleep_ms(...)` in watch loops so `SIGINT` and `SIGTERM` exit
cleanly right away.
