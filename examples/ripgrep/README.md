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
| `main.xo` | reads the settings, collects files, and runs the search tasks |
| `options.xo`, `usage.xo` | command line and help |
| `regex.xo`, `unicode.xo` | parser, compiler, lazy DFA to find lines, Pike VM for match positions |
| `glob.xo`, `types.xo`, `walk.xo` | ignore rules, file types, and the directory walk |
| `search.xo` | finds the lines of one file |
| `print.xo` | output formats |

## Differences from ripgrep

- Files are always reported in path order, as with `--sort path`.
- Not supported: `-U`, `-P`, `-z`, `-E`, `--json`, `--stats`, UTF-16 files,
  and the configuration file. The flags among these are errors.
- Regexes have no `\p{..}` classes, no class set operations (`&&`, `--`, `~~`),
  and no `(?-u)`.
- Errors for invalid patterns do not point at the position.

`tests/ripgrep.sh` compares the output with what ripgrep printed.
