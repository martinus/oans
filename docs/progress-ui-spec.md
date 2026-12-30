# Live progress UI — unification spec

Status: **draft for review** — no code written yet. Glyphs and colour are now
settled (see §7); this is close to implementation-ready. This proposes one unified
on-screen layout for every phase of a run so the tool looks like a single tool
throughout, instead of the three different live displays it grows today.

## 1. Motivation

A run passes through several kinds of work, each of which currently draws its own
kind of screen:

- **scanning + hashing** — `pscan_*` in `progress.c`: N per-worker lines on top,
  then a 3-line totals block (files, bytes, listing status). *(You said you like
  this one best — it's the template.)*
- **block-level extent search** — `psearch_*`: a lone `[####    %      ]` bar on a
  single line, no worker lines, no ETA. (This work is folded into the dedupe
  stage here — see §4/§6 — so it stops being its own screen.)
- **dedupe** — `pdedupe_*`: reuses the scan area (worker lines + a 3-line block:
  groups, reclaimed, status).
- **finished** — the last totals block is left frozen in place as scrollback.

They share plumbing (the reserved screen area, the relative-redraw, `pscan_printf`
for messages) but differ in what they show and how progress/ETA are expressed. The
goal is one layout, one mental model, driven by a single stage indicator — and a
consistent, colourful theme (§7).

## 2. Target layout

Bottom-anchored live block, redrawn in place (~10 fps on a tty). Colour is applied
per §7; the mockup below is monochrome (markdown can't show it):

```
… scrollback (completed messages, errors) …
                                                    ← one blank line
✔ scanning → ⠹ hashing → · dedupe → · done
[⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣧···············]  62% · ETA ~1m20s · 12,340 / 20,000 files · 6.1 GiB / 9.8 GiB · 210.0 MiB/s

32 threads:  3 map → 24 hash →  4 lock →  1 commit ·  0 idle
  hash     60.00%     2.0 GiB  /home/u/media/movie.mkv
  hash     72.45%   842.0 MiB  /home/u/…/archive/backup-2021.tar
  map                34.0 MiB  /home/u/photos/IMG_8123.CR3
  hash     23.33%     9.0 MiB  /home/u/…/src/linux/vmlinux.o
  lock               18.0 KiB  /home/u/…/repos/linux/mm/slub.c
  commit              4.0 KiB  /home/u/notes/todo.txt
  hash     25.00%     4.0 KiB  /home/u/notes/a.txt
  hash      0.00%     4.0 KiB  /home/u/notes/b.txt
```

Two sections, top to bottom. **Where the run is**:

1. **One blank line**, which sets the block off from the messages printed
   above it (an "Error 2: No such file or directory while opening
   directory …" line sat right on the block's first row).
2. **Stage line** — the four words `scanning hashing dedupe done`, each prefixed
   by a spinner (running), a tick (finished), or a dim dot (not started),
   joined by dim arrows (` → `; `->` off a tty) since they run in that order.
3. **Progress bar line** — for the current stage, the one the line above
   shows spinning (the right-most, §5): the bar, its percent and ETA, then
   the stage's numbers (§6), all on one line, with no stage name in front.

**What the threads do**, under a blank line that sets the sections apart:

4. **Thread header** — `N threads:` and the count per state over every
   slot (§3).
5. **Worker lines** — at most 8, the biggest files in progress, biggest
   first, each showing what that worker is doing *right now*, indented two
   spaces under the header.

The two sections used to be interleaved (rows, a summary line with a bar
of one braille cell per slot, then the stage's braille progress bar right
under it): two braille bars side by side showing different things read as
one. Now the only bar is the stage's, and the threads are counted in words.

Messages and errors are printed *above* the block (existing `pscan_printf`
behaviour) and scroll up into history; the block always stays at the bottom.

The block height is `min(N, 8) + 5` lines (blank + stage + bar + blank +
header + worker rows). With no slots at all (before the first worker
registers) the threads' section is left out, 3 lines.
The existing relative-redraw already handles a variable line count, terminal
scrolling, and resize, so this needs no new cursor bookkeeping.

## 3. The threads' section: header and worker lines

- **At most 8 lines** (`WORKER_ROWS_MAX`), for the slots working on the 8
  biggest files, biggest first (`total`; idle slots after every busy one,
  since their sizes are stale; ties by slot number, so equal rows keep their
  order between frames). A big file keeps its line, and its place, from its
  first byte to its last; ordering by bytes left put every file that had just
  started on top and pushed the ones being read off the screen. With 8 or
  fewer slots (a spinning disk) every slot gets a line. The dedupe phase
  inherits the scan's slots (`pscan_join(continues=true)`), so after an SSD
  scan it has 32 slots and 8 lines too, its 8 workers among them. `pscan_claim_slot`
  / `pscan_slot_idle` give a bounded, stable set of slots (bounded by pool size,
  not OS-thread churn); a known SSD runs 32 csum workers, and 32 lines, most of
  them idle, buried the stage line.
- **The dedupe phase covers its pool, not the scan's slots.** It keeps the
  scan's slots, 32 after a known SSD, while its pool runs `--dedupe-threads`
  workers, 8 say: the block showed 24 slots idle for the whole phase.
  `pdedupe_begin()` takes the pool's thread count (`dd.workers`), and in
  that phase the header and the rows cover that many slots (`8 threads:`):
  every slot no worker holds counts as idle, and a pool whose slots
  are not all registered yet (no scan came first) is its full size from the
  first frame. Workers claim the lowest idle slot, so at most that many are
  busy; if more ever were, they would all count.
- Each frame reads every slot's status and sizes once and sorts and draws from
  that snapshot, so a line's place and its contents agree.
- **No number.** A slot number (the slot's index, once the pid) said nothing
  about the file, so a line starts with its status word.
- **Two spaces** of indent under the header, then four columns, two spaces
  apart: the **status word**, the **percent**, the file's **size**, then the
  path. The words are the header's (`summary_word()`), so a line and the
  header name a state the same way: `hash`, `dedupe`, `map`, `lock`,
  `commit`, `idle`. The word is left-padded to the widest (`commit`,
  `dedupe`: 6).
- The numbers come before the path, in fixed right-aligned columns
  (`PCT_COL_W` 7, `"100.00%"`; `SIZE_COL_W` 10, `"1023.9 KiB"`), so their
  digits line up from row to row and frame to frame, and the paths start in
  one column. After the path, whose length varies, nothing lined up.
  - percent: `hash` / `dedupe` only, two decimals (`0.00%`); `map` / `lock` /
    `commit` read no bytes and leave it blank.
  - size: the whole file (a resumed file too, #159), every busy state.
  - `idle` — nothing after the word.
- **Colour** (per §7): the status word takes its per-state colour (`idle` dim
  gray); the path is default foreground; the percent takes the word's colour.
- Path ellipsizing, control-byte sanitising, and the 80-column fallback for
  zero-width ptys are kept exactly as they are (`ellipsize_path`,
  `sanitize_ctrl`). The path's middle is shortened to fit what the indent and
  the number columns leave. (Colour is added with SGR escapes that occupy zero columns, so
  the width budget is unchanged.)

**Thread header**, always, right above the worker lines, over all N slots
(whether they got a line or not):

```
32 threads:  3 map → 24 hash →  4 lock →  1 commit ·  0 idle
```

- `N threads:` (`1 thread:` for one slot), N the slots it covers: every
  slot in the scan, the pool's size in the dedupe phase.
- Then the count per state over all slots, each padded to the digits of
  the slot count (two for 32 slots), in a fixed order, the one a file goes
  through: `map`, `hash` (scan) or `dedupe` (dedupe phase), `lock`,
  `commit`, then `idle`. A dim ` → ` (`->` off a tty) joins the pipeline's states; idle is
  no step of it and follows a dim ` · `. The words are
  short, and the rows use the same. At 80 columns all five counts of 32
  slots fit (60 columns).
- **States are told by their words**; the colours only repeat them (each
  count in its state's colour, a zero dim). A reader who cannot tell blue
  `map` from magenta `commit`, or a theme that remaps the eight colours,
  loses nothing. There is no busy share: the `idle` count says it.
- **Every field stays at its column from frame to frame.** Each phase lists a
  fixed set of states, a zero count included (dim): the scan `hash`, `map`,
  `lock`, `commit`, `idle`; the dedupe phase `dedupe`, `lock`, `commit`,
  `idle` (the states its workers take). With the padding, a count going
  from 9 to 10 moves nothing. A state outside the phase's set (no worker
  takes one) is listed only while a slot is in it.
- **Smoothed.** On small files the workers pick up and finish files many
  times per frame, so one frame's counts jumped every redraw (and a per-file
  strip showed only its lowest level). The counts are an exponential moving
  average per state, `s += a·(c − s)` with `a = 1 − e^(−dt/τ)`, τ = 1 s,
  `dt` the time since the last frame: frames are not evenly spaced (a
  message routed above the block redraws it too), and the time base makes
  two frames of `dt1` and `dt2` move the average as far as one of
  `dt1 + dt2`. The first frame of a phase starts at its raw counts; the
  average starts over when the slot count changes, on the scan's closing
  frame (every slot drained, under `✔ hashing`) and when the dedupe phase
  takes over the scan's block (`pdedupe_begin()`). A frame with every slot
  idle shows its counts but does not start the average: the dedupe phase
  draws frames before its workers start, and started there the counts read
  1 of 6 busy workers a second later. So the header may still count work
  for a second after the rows below it have gone idle.
- The averages become whole counts by largest remainder: each state's floor,
  then one more for the states with the largest remainders, ties in the
  fixed order (so equal remainders do not trade a slot between frames). The
  counts add up to the slot count.
- On a narrow terminal the header drops whole counts from its end, so no
  count is cut in half, and the counts that fit keep the columns they have
  on a wide terminal; only a terminal narrower than `N threads:` cuts that.
- **Short terminal** (#286): the blank line, the stage line, the bar line,
  the second blank line and the header always take their rows; the worker
  lines get what is left (and one row for the cursor), at most 8, possibly
  0. A slot without a line is still counted in the header. At 6 rows or
  fewer, where no worker line fits beside them, the two blank lines go
  first: a block taller than the terminal scrolls its top off every frame.

Errors continue to pile up at the top (they're `pscan_printf`'d into scrollback,
above the live block) — unchanged.

## 4. Stage line

```
✔ scanning → ⠹ hashing → · dedupe → · done
```

Four fixed words in run order. Each gets a **state glyph** in front, and both the
glyph and the word are coloured by the stage's tri-state (§7):

| State       | Glyph (UTF-8)      | ASCII fallback | Colour (§7)              |
|-------------|--------------------|----------------|--------------------------|
| finished    | `✔`                | `[x]`          | green                    |
| running     | braille spinner    | `-\|/` cycle   | the stage's accent, bold |
| not started | `·`                | ` ` (space)    | dim gray                 |

- **Spinner**: braille cycle `⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏`, advanced one frame per redraw
  (~10 fps). A single global frame counter drives every running spinner so they
  animate in sync.
- **UTF-8 detection**: if `nl_langinfo(CODESET)` isn't `UTF-8`, fall back to the
  ASCII glyphs above and an ASCII progress bar (§5). (The tool already prints `…`
  unconditionally, so UTF-8 is the common case; the fallback is insurance.)

### Which stages run when

The four stages are **monotonic**: a glyph only ever advances
`not-started → running → finished`, never back. Two facts about the real control
flow shape the transitions:

1. **scanning ∥ hashing.** The directory walk (listing) and the csum pool run
   concurrently inside `scan_files()`. Listing finishes first
   (`pscan_finish_listing`); hashing finishes when the last discovered file is
   csummed. So early on, **both `scanning` and `hashing` spin** (in their own
   colours); then `scanning` ticks while `hashing` keeps spinning.
2. **the block-level extent search is part of dedupe, not a stage of its own.**
   `process_duplicates()` first loads and dedupes the identical files, then loops
   over windows of generations; each does: load extent hashes → dedupe extents →
   (partial mode) **block-level extent search** (`find_additional_dedupe` /
   `psearch`) → dedupe what it found. That searching recurs *inside* the dedupe
   phase and interleaves with the actual deduping, so it can't be a clean separate
   stage before dedupe.
   Instead it shows up as a sub-activity on the dedupe stage's **numbers** (§6) while
   the `dedupe` spinner stays lit.

Transitions:

- `scanning`: running at launch; ✔ at `pscan_finish_listing`.
- `hashing`: running at launch; ✔ when `scan_files` drains the csum pool.
- `dedupe`: running from `pdedupe_begin` (its analysis/search/dedupe passes) to
  `pdedupe_end`; ✔ at the end.
- `done`: ✔ once the whole run finishes (final screen, §8).

## 5. Progress bar + ETA

One bar for the **current stage** = the right-most stage currently spinning
(work advances left→right, so the right-most active stage is the live edge). During
the scan∥hash overlap that's `hashing`; afterwards `dedupe`.

```
[⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣧···············]  62% · ETA ~1m20s · 12,340 / 20,000 files · 6.1 GiB / 9.8 GiB · 210.0 MiB/s
```

- **Braille bar** (per your suggestion). Sub-cell ramp for the partial trailing
  cell:

  ```
  BAR_SUB   = (' ', '⡀', '⡄', '⡆', '⡇', '⣇', '⣧', '⣷', '⣿')   # 8 fill levels
  BAR_FULL  = '⣿'
  BAR_EMPTY = '·'
  ```

  Filled cells `⣿`, one partial cell from `BAR_SUB`, then `·` for the remainder.
  Surrounded by `[` … `]`.
- **Colour** (§7): the filled portion (`⣿` + the partial cell) is the current
  stage's accent colour; the empty `·` dots are dim gray; the `[` `]` brackets are
  default foreground.
- **No stage name in front of the bar.** The stage line right above names the
  running stage, and the bar follows its right-most spinning one, so a name
  there said it twice. (It was padded to `scanning`'s width plus two spaces,
  10 columns the numbers now use.) The bar starts the line, so its `[` stays
  in column 0 as the stage changes.
- **Bar length**: fixed inner width of **40** cells, 42 columns with the
  brackets. A terminal narrower than that cuts the bar.
- Percentage always shown, right after the bar. ETA shown only once measurable
  (`> 1s` elapsed and non-zero progress), formatted with `human_duration`.
  Percent/ETA sit to the *right* of the bar, so their varying length never moves
  the bar. The stage's numbers (§6) follow them on the same line.
- Every field after the bar is separated like the header's counts: two
  spaces before the first (the header has one, after its colon), a dim
  ` · ` before each later one. The
  indeterminate bar has no percent or ETA, so the numbers come first. On a
  narrow terminal the line drops whole fields from its end, as the header
  does, so no number is cut in half (`put_fitted()` alone cut "· reclaimed
  4.0 KiB" mid-word). At 80 columns the 42 columns of the bar leave 38:
  listing keeps both counts (`17,713 files · 17,712 need hashing`, up to
  six-digit counts) but not the rate; hashing keeps `P% · ETA ~T` and its
  files count while they fit (`92% · ETA ~0s · 9,274 / 22,006 files` fills
  the 80); dedupe keeps `P% · ETA ~T` and its group count while they fit
  (`99% · ETA ~0s · 960 / ~2,003 groups`, 79). The bytes, the rate, the
  batch and `reclaimed` need a wider terminal.
- **ASCII fallback** (non-UTF-8 locale): `[####------]` with `#`/`-`.

Per-stage bar semantics and ETA source:

| Stage     | Fraction                              | ETA source                                   |
|-----------|---------------------------------------|----------------------------------------------|
| scanning  | *indeterminate* until listing done¹   | none (unbounded until listing completes)     |
| hashing   | weighted work: `(bytes + w·files) / total` | `scan_eta_seconds()` (existing weighted ETA) |
| dedupe    | `done / max(estimate, queued)`, capped 99%² | `(total-done)/(done/elapsed)` (existing) |

¹ While listing is still in progress the *hashing* total isn't known, so the bar
is **indeterminate**: render a small bouncing/pulsing lit segment (in the stage
colour) rather than a bogus percentage. As soon as `pscan_finish_listing` fires,
the total is known and the bar switches to the determinate weighted form with an
ETA. This is the one visual state not present today and the only genuinely new
rendering code; everything else reuses existing counters.

² The dedupe total is deliberately fuzzy (`dbfile_count_dupe_groups()` estimate);
keep the current `~` marker and the 99% cap so the bar never sits at 100% while
work continues.

## 6. The stage's numbers

The current stage's concrete numbers, coloured per §7 (numbers stand out from
labels), as fields on the bar line after the percent and ETA (§5); there is
no line of their own. In every phase, the scan's closing frame included:

- **scanning** (before listing done): `48,120 files · 12,340 need hashing · 210.0 MiB/s`
  (the throughput appears once hashing, which overlaps the walk, has moved >1 s of data)
- **hashing**: `12,340 / 20,000 files · 6.1 GiB / 9.8 GiB · 210.0 MiB/s`
- **dedupe**: `512 / ~1,900 groups · batch 2/5 · reclaimed 3.4 GiB`; the batch
  only while extents and blocks are loaded by window, not for the whole files
  - before the first group is done, what the phase is doing instead
    (`analyzing duplicates`, `checking for deleted files`, …);
  - while the per-pass block-level extent search runs, it appends here so the work
    is visible without a separate stage:
    `512 / ~1,900 groups · searching extents 4,200/9,800 · reclaimed 3.4 GiB`

## 7. Colour theme

Colour is applied generously but with meaning — each state/role has a stable
colour so the eye can track it. All colour is **tty-only** and suppressed when
`NO_COLOR` is set or output isn't a tty; the layout stays fully legible in
monochrome. Emitted as ANSI SGR escapes (zero display columns). The codes below
are the proposed defaults, tunable in one table in the implementation.

**Palette roles** (ANSI):

| Role         | SGR       | Meaning / where used                                          |
|--------------|-----------|---------------------------------------------------------------|
| gray (dim)   | `2;37`/`90` | `idle`, empty bar dots, not-started stage, unit suffixes/separators |
| blue         | `34`      | `mapping` state; `scanning` stage accent                      |
| cyan         | `36`      | `hashing` state; `hashing` stage accent; hashing bar fill     |
| green        | `32`      | `deduping` state; `dedupe` stage accent; dedupe bar fill; finished ticks/words |
| yellow       | `33`      | `wait lock` state                                             |
| magenta      | `35`      | `commit` state                                                |
| bold bright  | `1;97`    | running stage word (bold on its accent)                       |

**Worker line:**
- status word → per state: `map` blue · `hash` cyan · `lock` yellow ·
  `commit` magenta · `dedupe` green · `idle` gray
- path → default foreground
- percent → the status word's colour; size → default foreground

**Thread header** (§3):
- `N threads:` → default foreground
- each count and its word (`18 hash`) → that state's colour, a zero count
  gray; the ` · ` separators → gray
- `NO_COLOR`: no colour; the words name every state

**Stage line** (tri-state, per §4 table):
- not started → dim gray dot + gray word
- running → the stage's accent colour (scanning blue · hashing cyan · dedupe
  green), bold, with the spinner in the same colour
- finished → green tick + green word

**Progress bar** (§5):
- filled `⣿` + partial cell → current stage's accent colour
- empty `·` → dim gray
- `[` `]` brackets → default

## 8. Non-tty, quiet, verbose

- **Not a tty**: no ANSI, no colour, no cursor moves, no spinner. Emit an
  append-only log: a one-line marker when each stage starts and finishes, plus a
  throttled progress line (e.g. every ~5 s or every +10%). This replaces today's
  1 Hz raw reprint and is friendlier to `tee`/journald.
- **`-q` (quiet)**: no live UI at all (unchanged). Counters still accumulate for
  the final summary and `--json`.
- **`-v` (verbose)**: per-item notices instead of the live block (unchanged); the
  block would fight the redraws. Stage-transition markers are still fine to print.

## 9. Finished screen

When the run ends, the live block is wiped and replaced in place by the final
state: the stage line fully ticked (all green), then a compact summary.

```
✔ scanning → ✔ hashing → ✔ dedupe → ✔ done
Scanned 20,000 files · 9.8 GiB · deduped 1,900 groups · reclaimed 3.4 GiB · 4m02s
```

This unifies the current two different endings (frozen scan totals vs. frozen
dedupe totals) into one line, fed by `pdedupe_counters()` + the latched scan
counts. The existing "Reclaimed is a logical figure" caveat still applies to the
reclaimed number; wording unchanged from today.

## 10. Edge cases

- **Tiny / warm no-op run**: stages flick to ✔ almost immediately; the final line
  still renders. No special-casing.
- **Nothing to hash** (all up to date): `hashing` bar reaches 100% instantly; fine.
- **Empty extent search** (`search_total == 0`): already guarded (#348); the
  dedupe numbers show the search reaching done without NaN.
- **Terminal resize / scroll**: handled by the existing relative-redraw + wipe;
  the taller/shorter block self-corrects each frame.
- **More concurrent items than slots**: impossible — slots are claimed per work
  item and bounded by pool size (see `pscan_claim_slot`).

## 11. Implementation map (for later, not part of this review)

All in `src/progress*.{c,h}` (map in `progress_int.h`); call sites in `oans.c`,
`scan_phase.c`, `dedupe_driver.c`, `dedupe_stream.c`, `find_dupes.c`, `run_dedupe.c` already exist and mostly
stay put.

- Add a single `enum stage { STAGE_SCAN, STAGE_HASH, STAGE_DEDUPE, STAGE_DONE }`
  with a per-stage state (`pending/running/done`) array, advanced by the existing
  lifecycle hooks (`pscan_finish_listing`, `pscan_join`, `pdedupe_begin`,
  `pdedupe_end`). No new threads — the existing single printer thread renders all
  of it.
- Fold `print_scan_progress` / `print_dedupe_progress` / the standalone
  `psearch_progress_thread` bar into **one** renderer: blank, stage line,
  the bar with the stage's numbers, blank, thread header, worker lines. `psearch` stops
  drawing its own bar and just feeds `search_processed/total` into the shared
  renderer as one of the dedupe stage's numbers, a
  sub-activity (it already does this when `dd.phase` is set — extend it to
  always).
- Add a small colour helper: a `colour(role)` → SGR-code table gated on
  `tty && !NO_COLOR`, plus a `sgr(...)` wrapper. Braille spinner-frame table and
  the `BAR_SUB` ramp as static const arrays.
- Reuse: `scan_eta_seconds`, `human_size`, `human_duration`, `ellipsize_path`,
  `sanitize_ctrl`, `pscan_printf`, the relative-redraw (`progress_home` /
  `progress_wipe` / `drawn_lines`).
- New rendering: the stage line, the braille block bar (colours), and the
  indeterminate (pulsing) bar for the pre-listing-complete window.

## 12. Resolved from review

- **Layout / stages**: blank, 4-stage line (`scanning hashing dedupe done`),
  the current stage's bar with its numbers on the same line; then blank,
  thread header, indented worker lines. Grouping / block-level extent search folded into the dedupe
  stage's numbers.
- **Worker lines**: no number, the header's short status word, a
  constant-width status column, two spaces of indent.
- **Progress bar**: no stage-name prefix (the stage line names it), 40-cell
  braille bar with the `BAR_SUB` ramp, `[` `]` brackets, dim-gray empty dots.
- **Spinner**: braille cycle.
- **Colour**: applied generously with per-role meaning (§7); `NO_COLOR`/non-tty
  suppress it.

Nothing outstanding blocks implementation. The only soft spot is the exact SGR
codes in §7 — a first pass to eyeball in a real terminal, easy to tweak.
