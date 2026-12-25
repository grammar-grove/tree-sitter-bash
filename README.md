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

- Only as many heredocs can wait for their bodies as fit in tree-sitter's 1 KB of scanner state, about 80 short ones.
- Two heredocs on one line must belong to the same command: `cat <<A <<B` parses, `cat <<A && cat <<B` does not.
- A command that starts on the heredoc line may end after the body, as in `cat <<E || {`, but not when a pipeline that
  goes on behind the body has a heredoc of its own, and words between the delimiter and an `||`, `&&` or `|` that ends
  the line, as in `cat <<E arg ||`, are not parsed.
- A heredoc ends at a delimiter line followed by `)` or a backtick even outside a command substitution, where Bash would
  keep reading.
- A `case` pattern that starts with a bracket expression followed by an expansion, `[+-]${flags}o)`, does not parse:
  telling a pattern from a word needs unbounded lookahead in the hand-written scanner.
- A command name that starts with a brace expansion, `{a,b}cmd`, is read as the start of a `{ }` group.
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
