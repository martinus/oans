---
paths:
  - "src/progress*.{c,h}"
  - "src/log.{c,h}"
  - "src/report.c"
  - "tests/integration/test_progress_tty.py"
---

Nothing prints past the live progress block (#179):

- Layout (#371, map in `progress_int.h`): `progress.c` holds the one `struct progress_state pstate` and the counters the engines write; `progress_tty.c` and `progress_json.c` render the state they are handed; `progress_printer.c` runs the printer thread, the phase starts and ends, and the log sink. Only `progress.c` and the public entry points in `progress_printer.c` name `pstate`. Links point from tty/json to `progress.c` and from the printer to all three; a call back into a renderer from `progress.c` is a link cycle `make lint-arch` fails (`progress_copy_path()` lives in `progress.c` for that reason).
  - The engines do not get the state passed in (#371 proposed it): 46 call sites in 9 files would change, and the log sink takes no context, so `pstate` would stay global anyway.
  - Renderer tests build a `struct progress_state` by hand and capture what `progress_tty_render()`/`progress_json_emit()` print (`test_progress.c`). Keep time out of the pinned bytes: a phase that starts now draws no ETA, and `bytes_scanned == 0` no rate. A test that steps the summary's average over frames calls `render_at(ps, now)` with its own times.
- The redraw moves up `drawn_lines`, so all output while a block is up goes through the `log.h` macros (`dprintf`/`vprintf`/`qprintf`/`eprintf`), never bare `printf`. They call `log_printf()`, which hands each message to the sink `main()` installs, `progress_log_sink()` (mechanism in `progress_printer.c`). `log.c` knows nothing of the block; a unit test without the sink prints plainly.
- Route on `printer.thread || progress_block_live()` (#179): `pscan_join(continues=true)` … `pdedupe_begin()` keeps a block up with no printer.
- Route whole lines (one call = one redraw); `report_scan_skips()` builds a `GString` first.
- Non-tty is untouched (`progress_block_live()` needs `term.tty`). `tests/integration/test_progress_tty.py` replays a pty; invariant: no worker-slot row or summary line survives a run (`_block_row()`).
- #203: `print_above_block()` writes to the caller's `FILE *`; the block is stdout-only. Keep both `fflush`es (erase before message, message before redraw) or streams interleave.
  - `--progress=json` shares stderr with diagnostics; consumers skip unparsable lines. Write each record as one buffer, not several `fprintf()`s (#286), or an `eprintf()` lands inside it.
- #286: redraw only if `progress_block_live()` held before the message (pipes got a block dump per `-v` line; the search printer redrew a dead block).
- #286: `progress_tty_render()` renders into a buffer; `put_fitted()` cuts each line to visible columns (escapes 0, UTF-8 glyph 1), because wrapped rows make `drawn_lines` undercount. `test_a_narrow_short_terminal_strands_nothing` needs both geometries.
  - Worker rows: at most `WORKER_ROWS_MAX` (8), sorted from one `struct slot_view` snapshot per slot per frame (`cmp_view`: biggest file first, idle last, ties by slot; `test_progress_tty_rows_are_the_biggest_files`), then the `all` summary line over every slot (`docs/progress-ui-spec.md` §3). A short terminal shrinks the rows, never the summary, which counts the rows that do not fit. The summary drops whole fields to fit the width itself: `put_fitted()` alone left "· 116" at 80 columns.
  - The summary line (bar grouped by state, `busy NN%`, counts) is a moving average per state with a time-based weight, `a = 1 - e^(-dt/τ)`, τ = `SUMMARY_TAU_US`: renders are uneven (a routed message redraws too), and a per-frame constant let a burst of messages drag it to the last frame. The raw counts jumped every frame on small files, and a per-file progress strip only ever showed its lowest level.
    - The average lives in `ps->term.summary` (`struct summary_ema`), serialized by `scan.mutex`, which every caller of `progress_tty_render()` holds; `progress_tty_summary_reset()` takes it. A phase's first frame starts at its raw counts (so fresh-state tests pin exact counts); it restarts on a new slot count and in `pscan_run()`/`pdedupe_begin()`, since the dedupe phase keeps the scan's slots and the count alone would not restart it, and before `pscan_join()`'s closing frame, which one step would have left at 17% busy over 8 idle rows.
    - An all-idle frame shows its counts but does not start the average (`primed` stays false): `pdedupe_begin()` draws frames before any dedupe worker runs, and started there the summary said 1 deduping, 2% busy beside 6 busy rows. No unit test reaches the reset call sites in `progress_printer.c`; check a change there in a pty capture of `-d`.
    - Every field keeps its column across frames: each phase lists a fixed state set, zeros included (`phase_state()`; dedupe workers take deduping, wait lock, commit, idle), counts padded to the slot count's digits, `busy` to three. Leaving zeros out or printing a bare `%u` moved every later field each time a count changed width or a state came and went; `test_progress_tty_summary_fields_keep_their_columns` measures it in visible columns.
    - Averages become whole cells once (`apportion()`, largest remainder, ties in `summary_order`), and the bar and the counts both draw those, so they agree and sum to the slot count. Rounding each count alone summed to more or fewer slots than there are.
  - A pty test that counts rows per frame splits the stream at the home (`ESC[nA`), and a frame may start with a message routed above the block.
  - Render into `render_to(ps)` (`term.rout`), never a swapped `stdout` (unlocked writers; TSan).
  - `log_printf()` preserves `errno` around any sink, because callers count by it (`filescan_count_errno_skip(stats, errno)`) and `open_memstream()`/`free()` clobbered it.
- #286: `main()` calls `progress_abandon()` on exit to restore the cursor a failed scan or signal left hidden; it writes nothing after a finished block.
