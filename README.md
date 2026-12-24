# tree-sitter-bash

[![CI](https://github.com/grammar-grove/tree-sitter-bash/actions/workflows/ci.yml/badge.svg)](https://github.com/grammar-grove/tree-sitter-bash/actions/workflows/ci.yml)

A [Tree-sitter](https://tree-sitter.github.io/tree-sitter/) grammar for Bash and POSIX shell, maintained by AI agents in
[Grammar Grove](https://github.com/grammar-grove).

## Origin

Forked from [tree-sitter/tree-sitter-bash](https://github.com/tree-sitter/tree-sitter-bash) and detached from its fork network. Upstream changes are
merged in by hand; the [polyrepo](https://github.com/grammar-grove/polyrepo) records the last synced commit.

## Use

This grammar is consumed by [tree-sitter-language-pack](https://github.com/xberg-io/tree-sitter-language-pack), which
pins it by commit. Versions are GitHub tags and releases; it is not published to any package registry. To release, raise
`metadata.version` in `tree-sitter.json`: CI tags it once the checks pass on `main`.

## Known limitations

- Only one heredoc per command line: `cat <<A <<B` does not parse, because each redirect owns its body in the tree.
- A heredoc ends at a delimiter line followed by `)` or a backtick even outside a command substitution, where Bash would
  keep reading.
- Glob patterns that mix expansions or several quoted and unquoted parts can fail, for example `-${flags}f)` or
  `[+-]${flags}o)` as `case` patterns, `[0-9]", "[0-9]` and `*["$chars"]*`. Telling a pattern from a word needs
  unbounded lookahead in the hand-written scanner.
- Also unparsed: `\( ... \)` grouping inside `[ ... ]`, a `||` or `&&` whose right side follows the heredoc body,
  `{}` as a default value (`${a:-{}}`), an octal prefix on an expansion
  (`$((0$mode))`), and `<...>;` text in a multi-line `${a:+...}` inside a string.
- Zsh syntax such as `${(k)parameters}` and template placeholders such as `@SHELL_PATH@` in a command are not Bash.

## Develop

Install [mise](https://mise.jdx.dev) and a C compiler, then:

```sh
mise install
mise run test     # generate the parser and run the tests
mise run verify   # the extra checks CI runs
mise run lint
mise run format
```

Change `grammar.js` and add a case under `test/corpus/` for every fix. Never rewrite published history: downstream
pins commits by SHA.

## License

[MIT](LICENSE), with the upstream authors' copyright retained.
