# ripgrep in xo

Searches directories for lines that match a regex, leaving out hidden files,
binary files, and what `.gitignore`, `.ignore`, and `.rgignore` name. Flags,
output, and exit codes follow ripgrep 16; `rg --help` lists the flags.

```sh
xo build examples/ripgrep/main.xo -o rg
./rg -n 'fn \w+' src

xo run examples/ripgrep/main.xo -- -n 'fn \w+' src
```

| Module | Does |
| --- | --- |
| `main.xo` | runs a search from arguments to exit status |
| `options.xo` | the command line; the help text is the table of flags |
| `pattern.xo` | makes one regex of the patterns and the flags about them |
| `walk.xo`, `glob.xo`, `types.xo` | the directory walk, ignore rules, and file types |
| `crew.xo` | searches files, and parts of large ones, in tasks, and writes what they give in order |
| `input.xo` | reads files: compressed, through `--pre`, or in other encodings |
| `search.xo` | finds what matches in one file, or in a part of it |
| `print.xo`, `json.xo`, `color.xo` | output formats, colors, and links |
| `util.xo` | small helpers |

Matching is `std/regex`, a regex engine in C (`runtime/regex/`) for the syntax of
Perl: byte-set prefilters with AVX2, a lazy DFA to find matches, and a
backtracker for groups, look-around, and backreferences.

## Differences from ripgrep

- Patterns are always in the syntax of Perl, as with `-P`, which is accepted and
  does nothing. The engine is not PCRE2: look-behinds of any length work, and
  verbs like `(*UTF)`, recursion, and `\G` do not.
- The order of files without `--sort` is the same in every run.
- `--generate` is an error. `--debug`, `--trace`, `--line-buffered`, and the
  size limits are accepted and do nothing.
- Unicode is version 17 rather than 16.
- `--crlf` with colors leaves lines that end in `\n` as they are.

`tests/ripgrep.sh` compares the output with what ripgrep 16 printed.
