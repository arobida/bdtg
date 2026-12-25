# bdtg

[ast-grep](https://ast-grep.github.io) 0.51.4 rewritten in Blood: search, lint and rewrite code by syntax tree.

```sh
tools/build-native.sh [TRAINING_DIR]   # once: tree-sitter + 29 grammars -> vendor/lib/libbsg.a
blood build -o bdtg
./bdtg -p 'foo($A)' -r 'bar($A)' -l ts src
```

Give `build-native.sh` a directory of source code to optimise the parsers for it (about 20% faster parsing).

Commands, rule files, `sgconfig.yml` and output formats are ast-grep's: `run`, `scan`, `test`, `new`, `outline`,
`lsp`, `completions`. Run `bdtg --help` for options.

## How it works

`csrc/shim.c` parses with tree-sitter on a per-thread arena and flattens the tree into 32-byte records. `csrc/fast.c`
replaces tree-sitter's parse loop with a plain LR parser wherever the text is unambiguous and free of syntax errors,
and `csrc/lexer_inline.h` inlines the generated lexers' character reads. Together they parse about twice as fast as
stock tree-sitter and build the same trees. Everything else is Blood and walks that array: patterns (`pattern.blood`), rules (`rule.blood`, `config.blood`), fixes
(`fix.blood`, `transform.blood`), commands (`run.blood`, `scan.blood`, ...). Files that cannot contain a literal every
match needs are never parsed, which is where the large speedups come from.

## Differences from ast-grep

- Not implemented: `--follow`, `--inspect`, prompts in `new` and `test --interactive`, `metaVarChar` other than `$`,
  word-level highlights in coloured diffs, `--custom-languages trust|revoke` (existing trust is honoured).
- Regular expressions use Blood's `regex` package, not Rust's `regex` crate.
- Editor fixes for rules with custom `labels` replace the match. ast-grep replaces the label's range.
- `outline` rules come from ast-grep's repository, which is slightly ahead of the 0.51.4 binary.

## Development

`blood test` runs the unit tests. `tests/parity.py BDTG CORPUS` compares output with an installed `ast-grep`.
`tests/parser_check.py CORPUS [SEED...]` compares the fast parser with stock tree-sitter on real and corrupted files.
Run it after changing `csrc/` or updating a grammar.
`tools/gen_langs.py` and `tools/gen_outline.py` regenerate the language and outline tables from ast-grep's source.
