# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

`bleedeo` is a [Blood](https://github.com/anomalyco/blood) package. It is still the `blood new` scaffold: `package.blood` is the manifest, `main.blood` holds the entry point and tests.

## Commands

```sh
blood check                # type and ownership checks
blood lint                 # --fix to apply fixes
blood test                 # results are cached
blood test -k greets       # single test, by name substring
blood run
blood build                # writes ./bleedeo (gitignored)
```

`blood` lives in `~/.blood/bin`. Builds need Clang 16+.

## Blood

Native-compiled language with compile-time ownership checks and no GC. It is pre-alpha and syntax changes between releases, so check the installed docs instead of guessing:

- `~/.blood/default/share/skill/SKILL.md`: read before writing Blood code
- `blood guide <topic>`: `language`, `std`, `ownership`, `effects`, `testing`, `traps` (`blood guide list` for all)
- `blood map --sig 'std.*<keyword>*'` and `blood pkg search <keyword>`: look for existing code before writing a helper

Essentials:

- Functions declare services and errors: `fn f(x: T) -> U needs { S } fails { E }`. `?` propagates errors, `??` supplies a fallback.
- `provide { Impl } { ... }` supplies a service, so tests can swap in fakes such as `std.sys.MemFs`.
- Parameters borrow by default; `mut` and `move` are explicit at the call site: `f(mut x)`, `f(move x)`.
- Tests are `test "name" { assert ... }` blocks, inline or in a sibling `*_tests.blood`.
