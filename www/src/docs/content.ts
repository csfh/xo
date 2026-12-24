export type DocsBlock =
  | { kind: "p"; text: string }
  | { kind: "code"; code: string; language?: string }
  | { kind: "list"; items: { term: string; text: string }[] };

export type DocsSection = {
  title: string;
  blocks: DocsBlock[];
};

export type DocsPage = {
  path: string;
  category: string;
  title: string;
  summary: string;
  sections: DocsSection[];
};

export type DocsNavLink = {
  label: string;
  to: string;
};

export type DocsNavGroup = {
  title: string;
  links: DocsNavLink[];
};

export function headingId(heading: string): string {
  return heading
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-|-$/g, "");
}

export const docsNavigation: DocsNavGroup[] = [
  {
    title: "Start",
    links: [
      { label: "Overview", to: "/docs" },
      { label: "Idiomatic xo", to: "/docs/idiomatic" },
    ],
  },
  {
    title: "Language",
    links: [
      { label: "Leaders", to: "/docs/leaders" },
      { label: "Values & types", to: "/docs/values" },
      { label: "Shapes & methods", to: "/docs/shapes" },
      { label: "Closures", to: "/docs/closures" },
      { label: "Results & unions", to: "/docs/results-unions" },
      { label: "Modules & std", to: "/docs/modules" },
    ],
  },
  {
    title: "Compiler",
    links: [{ label: "Toolchain & hot swap", to: "/docs/toolchain" }],
  },
];

export const docsPages: DocsPage[] = [
  {
    path: "/docs",
    category: "Start",
    title: "Overview",
    summary:
      "xo is a small compiled language with sigil-led statements, Julia-style specialization, region inference with refcount fallback, and one LLVM-C backend.",
    sections: [
      {
        title: "First program",
        blocks: [
          {
            kind: "p",
            text: "Every program starts at top level without a main wrapper. Import std/io to print output.",
          },
          {
            kind: "code",
            code: `/ std/io

$ fib = (n) {
  ? n < 2 {
    ^ n
  }
  ^ fib(n - 1) + fib(n - 2)
}

io.print(fib(10))`,
          },
          {
            kind: "code",
            language: "shellscript",
            code: `xo run examples/fib.xo
xo build -o fib examples/fib.xo`,
          },
        ],
      },
      {
        title: "Compilation pipeline",
        blocks: [
          {
            kind: "p",
            text: "The compiler runs lex, parse, check (name resolution and per-specialization type inference), typed CFG IR lowering, region/escape inference with RC fallback, verification, and LLVM-C code generation.",
          },
          {
            kind: "list",
            items: [
              { term: "xo run / xo bench", text: "Compiles per function and executes in-process via ORC LLJIT." },
              { term: "xo build", text: "Links the same cached PIC .o files plus a tiny glue object into a native executable." },
              { term: "xo run --watch", text: "Reloads edited files and swaps changed functions atomically through a dispatch table." },
              { term: "xo hash / xo cache", text: "Inspects BLAKE3 content hashes and manages the shared per-function object cache." },
            ],
          },
        ],
      },
      {
        title: "Exit codes",
        blocks: [
          {
            kind: "p",
            text: "Top-level ^ never prints. unit exits 0, signed and unsigned integers exit with their value (low 8 bits), and any other type exits 1. Top-level ! releases its payload and exits 1.",
          },
        ],
      },
    ],
  },
  {
    path: "/docs/leaders",
    category: "Language",
    title: "Leaders",
    summary: "Statements start with a single glyph that declares what the line does.",
    sections: [
      {
        title: "Bindings and declarations",
        blocks: [
          {
            kind: "list",
            items: [
              { term: "$", text: "Immutable binding or function declaration." },
              { term: "~", text: "Mutable binding or reassignment." },
              { term: "#", text: "Compile-time constant." },
              { term: "%", text: "Named shape declaration." },
              { term: "@", text: "Shape extension block for methods." },
              { term: "/", text: "Module import (for example, / std/io)." },
              { term: "\\", text: "Module export (for example, \\ print)." },
            ],
          },
        ],
      },
      {
        title: "Control flow",
        blocks: [
          {
            kind: "list",
            items: [
              { term: "?", text: "Conditional branch (if)." },
              { term: ":", text: "Else branch, conditional else, or default match arm." },
              { term: "*", text: "Loop (infinite, while condition, range, or list iteration)." },
              { term: "|", text: "Match expression statement (also boolean true literal inside expressions)." },
              { term: "^", text: "Return a value (or bare ^ for unit)." },
              { term: "!", text: "Return an error value (produces result(Ok, Err))." },
              { term: "<", text: "Break out of the enclosing loop." },
              { term: ">", text: "Continue to the next loop iteration." },
              { term: ";", text: "Line comment." },
            ],
          },
        ],
      },
    ],
  },
  {
    path: "/docs/values",
    category: "Language",
    title: "Values & types",
    summary: "Explicit numeric widths, no implicit conversions, lists, ranges, and strings.",
    sections: [
      {
        title: "Primitives and casts",
        blocks: [
          {
            kind: "p",
            text: "Primitive types are bool (| and _), signed integers (i8..i64), unsigned integers (ui8..ui64, byte), floats (f32, f64), str, and unit. Untagged integer literals adopt the type demanded by context and default to i64.",
          },
          {
            kind: "p",
            text: "xo never inserts implicit numeric conversions. Cast explicitly with <T> (expr).",
          },
          {
            kind: "code",
            code: `$ avg = total / <f64> (scores.len)
$ small = <ui8> 255`,
          },
        ],
      },
      {
        title: "Strings, bytes, locators, and durations",
        blocks: [
          {
            kind: "p",
            text: "Single quotes create plain strings ('text'); double quotes decode escapes and interpolate {expr} holes. Byte strings (b'...' / b\"...\") and locators (p'...' / p\"...\") share str's immutable slice representation and .len, equality, and ordering; bytes also supports +, b[i], and byte iteration. Durations (us, ms, s, m, h, e.g. 5s, 5010ms, 1h) are i64 nanosecond counts supporting +, -, unary -, and comparisons without mixing with integers.",
          },
          {
            kind: "code",
            code: `io.print('plain text')
io.print("sum = {total}")
$ raw = b'hi' + b'!'
$ loc = p"/var/{name}/file.txt"
$ timeout = 5s + 10ms`,
          },
        ],
      },
      {
        title: "Lists and ranges",
        blocks: [
          {
            kind: "p",
            text: "Lists are written [a, b, c]. Use xs.len for length, xs[i] for bounds-checked indexing, and ~ xs[] = val to append. Ranges a..b are inclusive and run directly in * x: a..b loops.",
          },
          {
            kind: "code",
            code: `~ primes = [0]
~ primes = []
* i: 2..20 {
  ~ primes[] = i
}`,
          },
        ],
      },
    ],
  },
  {
    path: "/docs/shapes",
    category: "Language",
    title: "Shapes & methods",
    summary: "Named structs declared with % and extended with @.",
    sections: [
      {
        title: "Declaring shapes",
        blocks: [
          {
            kind: "p",
            text: "Use lowercase snake_case names for shapes. Fields with defaults can be omitted when constructing with name{}.",
          },
          {
            kind: "code",
            code: `% point {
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
io.print(p)`,
          },
        ],
      },
      {
        title: "Receiver chaining",
        blocks: [
          {
            kind: "p",
            text: "Inside a method, . accesses the implicit receiver. A method with no ^ returns . automatically so mutating calls chain cleanly.",
          },
        ],
      },
      {
        title: "Anonymous objects",
        blocks: [
          {
            kind: "p",
            text: "Anonymous { k: v } objects are structural stack value types with mutable (~) fields. Field order does not affect the type: fields are sorted byte-wise for layout and printing ({ a: 1, b: \"x\" }, or {} for empty). They support field access/writes, structural equality, match value arms, and # constants.",
          },
          {
            kind: "code",
            code: `$ a = { y: 2, x: 1 }
$ b = { x: 1, y: 2 }
io.print(a == b)`,
          },
        ],
      },
    ],
  },
  {
    path: "/docs/closures",
    category: "Language",
    title: "Closures",
    summary: "First-class functions with capture-by-value semantics and zero-overhead specialization.",
    sections: [
      {
        title: "Capturing by value",
        blocks: [
          {
            kind: "p",
            text: "Nested functions capture outer bindings by value at closure creation time. Mutating an outer ~ variable afterward does not affect an already-created closure.",
          },
          {
            kind: "code",
            code: `$ make_adder = (n) {
  ^ (x) {
    ^ x + n
  }
}

$ add5 = make_adder(5)
io.print(add5(3))`,
          },
        ],
      },
      {
        title: "Static vs erased callables",
        blocks: [
          {
            kind: "p",
            text: "Passing a function or closure directly to a helper preserves static specialization (TYPE_KIND_FN) with direct calls and region-allocated environments. When distinct functions of the same signature meet in a list, shape field, conditional branch, or ~ reassignment, xo erases them to fn(T1, ...) -> R with an RC-managed environment.",
          },
          {
            kind: "code",
            code: `$ add = (a, b) {
  ^ a + b
}
$ mul = (a, b) {
  ^ a * b
}
$ ops = [add, mul]
io.print("{ops[0](3, 4)}, {ops[1](3, 4)}")`,
          },
        ],
      },
    ],
  },
  {
    path: "/docs/results-unions",
    category: "Language",
    title: "Results & unions",
    summary: "Unboxed result(Ok, Err) error returns and canonical shape unions.",
    sections: [
      {
        title: "Result returns",
        blocks: [
          {
            kind: "p",
            text: "Using ! expr inside a function produces result(Ok, Err). Functions with only ! (or bare ^ / falloff) produce result(unit, Err). Match both cases exhaustively with $ and ! (or add : as fallback).",
          },
          {
            kind: "code",
            code: `$ div = (a, b) {
  ? b == 0 {
    ! 'div by zero'
  }
  ^ a / b
}

| div(10, 2) {
  $ v {
    io.print("ok:{v}")
  }
  ! e {
    io.print("err:{e}")
  }
}`,
          },
        ],
      },
      {
        title: "Tagged shape unions",
        blocks: [
          {
            kind: "p",
            text: "Distinct shapes that meet in returns, lists, shape fields, or ~ reassignments unify into a canonical flattened union(S0, S1, ...). Inside a % shape match arm, access fields and methods via . or via the narrowed subject identifier.",
          },
          {
            kind: "code",
            code: `% circle {
  ~ r = 0.0
}
% rect {
  ~ w = 0.0
  ~ h = 0.0
}

$ area = (s) {
  | s {
    % circle {
      ^ 3.14 * .r * .r
    }
    % rect {
      ^ s.w * s.h
    }
  }
}`,
          },
        ],
      },
      {
        title: "Unboxed layout and safety",
        blocks: [
          {
            kind: "p",
            text: "Results and unions lower to an unboxed { i8 tag, [N x align_int] payload } struct with zero heap allocation for the wrapper. Internal tag-dispatched helpers handle RC retain/release, structural == / !=, printing, and string interpolation.",
          },
        ],
      },
    ],
  },
  {
    path: "/docs/modules",
    category: "Language",
    title: "Modules & std",
    summary: "Import modules with /, export public symbols with \\.",
    sections: [
      {
        title: "Imports and exports",
        blocks: [
          {
            kind: "p",
            text: "Each / import binds its last path segment (/ std/io binds io, / ./math binds math). Everything stays module-private unless exported with \\ name or \\ a, b.",
          },
          {
            kind: "code",
            code: `/ std/io
/ std/time
/ ./helpers

\\ run_job`,
          },
        ],
      },
      {
        title: "Embedded standard library",
        blocks: [
          {
            kind: "list",
            items: [
              { term: "std/io", text: "io.print(x) prints any value; io.write, io.eprint, io.read, and io.read_lines cover the standard streams, and io.hold() with io.held() collects what a task writes." },
              { term: "std/str", text: "str.from(x) converts printable values to str." },
              { term: "std/os", text: "os.args() lists the arguments after --, os.env(name) reads a variable, and os.run(command, input) runs a program." },
              { term: "std/fs", text: "fs.read(path), fs.map(path), fs.list(path), fs.kind(path), and fs.stat(path) read files and directories." },
              { term: "std/regex", text: "regex.compile(pattern, flags) gives a regex for has, find, find_all, and replace, in Perl syntax." },
              { term: "std/time", text: "time.sleep_ms(ms) (interruptible) and time.now_ms() or time.now_ns() (monotonic)." },
            ],
          },
        ],
      },
    ],
  },
  {
    path: "/docs/toolchain",
    category: "Compiler",
    title: "Toolchain & hot swap",
    summary: "Commands, BLAKE3 per-function caching, and live hot code swapping.",
    sections: [
      {
        title: "Commands",
        blocks: [
          {
            kind: "code",
            language: "shellscript",
            code: `xo run [-p] [--json] [--no-cache] [--watch] <file>
xo bench [-n <N>] [--warmup <W>] [--json] [--no-cache] <file>
xo build [-o <out>] [-p] [--json] [--no-cache] <file>
xo hash <file>
xo cache stats|clear
xo check <file>
xo ir <file>
xo llvm <file>`,
          },
        ],
      },
      {
        title: "BLAKE3 per-function cache",
        blocks: [
          {
            kind: "p",
            text: "Each specialized function is hashed canonically from its normalized IR, signature (without name), structural types, placement, and callee hashes (Tarjan SCCs handle direct and mutual recursion). Compiled PIC objects live under $XO_CACHE_DIR/v16/fn/<hh>/<64-hex>.o and are shared by run, bench, and build.",
          },
          {
            kind: "p",
            text: "Pass --no-cache or set XO_NO_CACHE=1 to bypass the cache. Comments, formatting, local/function renames, and file moves do not change hashes.",
          },
        ],
      },
      {
        title: "Live hot swap",
        blocks: [
          {
            kind: "p",
            text: "xo run --watch compiles functions with indirect atomic dispatch through @xo.slot.<id> and caches them separately under v16/hs/. Editing a helper swaps only that function in place while preserving loop state. Failed edits report diagnostics and leave the running generation untouched.",
          },
        ],
      },
    ],
  },
  {
    path: "/docs/idiomatic",
    category: "Start",
    title: "Idiomatic xo",
    summary: "Conventions matching the compiler, standard library, and repository examples.",
    sections: [
      {
        title: "Naming and formatting",
        blocks: [
          {
            kind: "p",
            text: "Use lowercase snake_case for variables, functions, methods, parameters, modules, and % shapes. Sigils already name the binding role, so capitalization carries no type meaning. Indent with 2 spaces, put one statement per line, and write short ; comments.",
          },
        ],
      },
      {
        title: "Bindings and control flow",
        blocks: [
          {
            kind: "p",
            text: "Default to $. Reach for ~ only when you reassign or mutate through the binding. Use # for compile-time constants. Prefer flat early returns over nested ? / : chains, and use * x: a..b or * x: xs when you need every value or element.",
          },
        ],
      },
      {
        title: "Hot-swap friendly loops",
        blocks: [
          {
            kind: "p",
            text: "Keep evolving logic in small helper functions and loop state in the outer loop or a shape. Sleep with time.sleep_ms(...) so SIGINT and SIGTERM exit cleanly.",
          },
          {
            kind: "code",
            code: `/ std/io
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
}`,
          },
        ],
      },
    ],
  },
];

export const docsPageByPath = new Map(docsPages.map((page) => [page.path, page]));
