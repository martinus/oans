---
paths:
  - "docs/man/**"
  - "completion/**"
  - "scripts/lint-options.py"
---

# The man page

- An option is listed by hand in four places: `long_ops[]` (`src/cli.c`), OPTIONS here, `help()` (`src/report.c`), `completion/zsh/_oans`. `scripts/lint-options.py` (in `make lint`) compares them both ways, and flags any bold option oans does not have.
- `make doc` builds the man page from `docs/man/oans.md` with `pandoc` (on `PATH` via `devenv.sh`). roff escapes `-` as `\-` in the generated `.8`.
- Without pandoc (sandbox without GitHub): `make pandoc` fetches a pinned `pypandoc_binary` from PyPI into `.pandoc/`, which `make doc` uses (devenv uses `OANS_PANDOC_BIN`). It is pandoc 3.9, newer than the committed `.8`'s, so a full `make doc` reformats the whole file; expected.
- pandoc ≥3.9 collapses a tight multi-paragraph def-list item (e.g. `--hashfile`): for every multi-paragraph option, put a blank line after the term and keep the guarding `<!-- -->`.
