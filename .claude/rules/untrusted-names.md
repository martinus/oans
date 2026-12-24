---
paths:
  - "src/term.{c,h}"
  - "src/progress_tty.c"
  - "src/exclude.c"
  - "src/report.c"
  - "scripts/lint-escape.py"
  - "scripts/test_lint_escape.py"
  - "tests/integration/test_escape_names.py"
---

# File names are untrusted input (#202)

- Every printed path goes through `sanitize_ctrl()`/`path_for_display()` (`src/term.c`): C0, DEL and UTF-8 C1 become `\t`/`\n`/`\r`/`\xNN`. A raw `\r` rewrites the line above; `ESC[2J` clears the screen.
- Escape at the print site, never the stored string: `declare_display_path(disp, p);` then print `disp` (a declaration macro like `declare_alloc_tracking()`). Not a statement expression: `({ ... })` frees the string before `printf`. Not a thread-local buffer like `pretty_size()`: paths exceed `PATH_MAX` (#117), and a truncated name names another file.
- Hot path: escape inside the printing branch. `scan_filter()` and `is_excluded()` escape their `-v` messages inside `if (verbose)` (`vprintf`'s guard is too late); `probe_fs()` escapes once at the top.
- `ctrl_seq_len()` alone defines dangerous bytes; `sanitize_ctrl()` renders `\xNN`, `print_json_str()` `\u00NN`. Add encodings (U+2028, C1) there only.
- A command printed to be pasted (the replay hint, `--stats`' "replayed by") goes through `shell_quote()` instead: `path_for_display()` is for reading, and its `\xNN` names another file. It spells control bytes as octal in `$'...'`, both bytes of a C1. `g_shell_quote()` passes them raw to the terminal, so it only gets a word that has none.
- Clean names take the `has_ctrl()` fast path (exact `strdup`); the progress row skips the copy. Worst case `SANITIZE_CTRL_MAX` (4) bytes per byte; `sanitize_ctrl()` truncates at the last complete escape.

## `make lint`: `scripts/lint-escape.py`

- Like `lint-longpath.py`: flags a path-shaped identifier passed to a printf-family macro. Waive with `escape-ok: <why>`; the only valid case so far is the hashfile path. `scripts/test_lint_escape.py` pins every argument position (the last one was missed, #276).
- It reads each argument as an expression, not a spelling (#362): a regex for "path name, then `,` or `)`" missed `f ? f->filename : "(null)"` and `ctxt->ioctl_file->filename` (a chain not in its list), five raw prints in `dedupe.c`, four under `--debug`. Any chain whose last name is in `PATH_LEAVES` counts, in either `?:` arm, cast or parenthesised; a condition, `*p`, `p[0]` or another call's argument does not. A new path variable name goes in `PATH_LEAVES`, a new shape in the self-test first.

## Tests

- Pinned by `tests/integration/test_escape_names.py` (no raw `\x1b`/`\r`/`\x07`/`\x7f` on either stream, any report mode) and `test_progress_tty.py::test_a_crafted_name_cannot_inject_ansi_into_the_block`. Assert on bytes (`text=False`) of a crafted name.
- `--debug` output is pinned in the unit suite too (`test_dedupe_io_debug_output_escapes_names` in `test_run_dedupe.c`: the fake filesystem reaches the clamp message, and `mutate.py` sees it).
