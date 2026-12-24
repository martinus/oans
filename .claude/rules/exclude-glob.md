---
paths:
  - "src/glob.{c,h}"
  - "src/exclude.{c,h}"
  - "tests/unit/test_exclude.c"
  - "tests/unit/test_glob.c"
  - "tests/integration/test_exclude.py"
  - "src/cli.c"
---

# `--exclude` matching (`src/glob.{c,h}`)

- `.gitignore` syntax, not `fnmatch`: bare name = basename at any depth, leading `/` = absolute anchor, interior `/` = any depth, trailing `/` = dirs only, `*` stops at `/`, `**` does not, a `*` that is a whole component needs a character (`*/tmp` is not `/tmp`; compared with `git check-ignore`, which differs only in anchoring an interior `/`). No negation (`!`), deliberately.
- 1.6.0 broke compatibility (#147: full-path `fnmatch` made `--exclude node_modules` match nothing). Stored patterns replay under the new semantics; no syntax versioning.
- All patterns join into one PCRE2 `GRegex` (cost independent of count); exact absolute paths skip it via a hash lookup.
  - PCRE2 refuses a regex over 64 KiB compiled, which about 1,300 patterns reach together (the run aborted): `join_split()` then halves the list until each part compiles. A single pattern over the limit fails in `glob_set_add()`, so `glob_set_compile()` cannot fail.
- Every pattern compiles twice (#283), UTF-8 and `G_REGEX_RAW`, and `raw_path()` picks per name: PCRE2 leaves invalid UTF-8 undefined (`*.iso` missed `caf\xe9.iso`). Do not translate `?`/classes to byte sequences: in non-UTF-8 names a byte is a character.
  - Both use `DOTALL` (`**` stopped at `\n`) and `DOLLAR_ENDONLY` (`foo` excluded `foo\n`). A class never matches `/`; POSIX classes (`[[:digit:]]`) pass through. The property generator draws `\n`, `\xe9`.
- Compile once (`exclude_compile()` in `filescan_init()`) on the main thread before walkers exist, never lazily or later; read-only afterwards, so no lock.
  - "Compiled" includes the JIT: GLib JIT-compiles a `GRegex` on its first match, unlocked, so `glob_set_compile()` matches every regex once (`jit_now()`). Without it two walkers first meeting an excluded path JIT-compiled one per-pattern regex at once: a race inside PCRE2 that TSAN cannot see, found as an 80-byte ASAN leak in `test_interior_slash_matches_any_depth` (2 in 300 scans). A new `GRegex` a walker matches gets the same call.
- A root named inside an excluded directory is scanned: naming it is explicit. `is_excluded()` asks about the root itself only, never its ancestors.
- The hashfile and its `-wal`/`-shm` go in via `add_exclude_path()` (literal, from `cli_parse()`), never as globs: `*` or `[` in that path must not be a wildcard.
- Per-pattern match flags back the "matched nothing" warning; `attribute()` marks every pattern that matches an excluded path, not only the first, or an overlapping one draws a false warning. That search tries every never-matched pattern on every excluded path (1,000 patterns: 83 -> 262 us per path), so it ends after `OVERLAP_TRIES_MAX` tries per run; a pattern then passed over (`unchecked`) draws no warning. `glob_set_stat()` enumerates user patterns only.
- The set lives until `filescan_release()`: the prune matches stored rows against it (`hashfile-sqlite.md`), each directory below the root and then the file, as the walk would have met them.
- A path handed to the matcher needs defined bytes past its end: PCRE2's JIT reads a word at a time, and memcheck flags the branch. Zero the tail (`process_dir()`, `descent_begin()`), or the valgrind legs fail.
