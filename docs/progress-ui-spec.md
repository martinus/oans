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
✔ scanning   ⠹ hashing   · dedupe   · done
hash    /home/u/media/movie.mkv  1.2 GiB/2.0 GiB (60.00%)
hash    /home/u/…/archive/backup-2021.tar  610.0 MiB/842.0 MiB (72.45%)
map     /home/u/photos/IMG_8123.CR3  (size: 34.0 MiB)
hash    /home/u/…/src/linux/vmlinux.o  2.1 MiB/9.0 MiB (23.33%)
lock    /home/u/…/repos/linux/mm/slub.c  (size: 18.0 KiB)
commit  /home/u/notes/todo.txt  (size: 4.0 KiB)
idle
idle
⣿⣿⣿⣶⣀⣤··························  busy  19% ·  3 hash ·  1 map ·  1 lock ·  1 commit · 26 idle
hashing   [⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣧···············]  62% · ETA ~1m20s · 12,340 / 20,000 files · 6.1 GiB / 9.8 GiB · 210.0 MiB/s
```

Structure, top to bottom:

1. **One blank line**, which sets the block off from the messages printed
   above it (an "Error 2: No such file or directory while opening
   directory …" line sat right on the block's first row).
2. **Stage line** — the four words `scanning hashing dedupe done`, each prefixed
   by a spinner (running), a tick (finished), or a dim dot (not started).
3. **Worker lines** — at most 8, the biggest files in progress, biggest
   first, each showing what that worker is doing *right now*. No header line
   above them. Then the **summary line** over every slot (§3).
4. **Progress bar line** — for the current stage, prefixed by that stage's
   name: the bar, its percent and ETA, then the stage's numbers (§6), all on
   one line.

Messages and errors are printed *above* the block (existing `pscan_printf`
behaviour) and scroll up into history; the block always stays at the bottom.

The block height is `min(N, 8) + 4` lines (blank + stage + worker rows +
summary + bar).
The existing relative-redraw already handles a variable line count, terminal
scrolling, and resize, so this needs no new cursor bookkeeping.

## 3. Worker lines (top region)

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
  scan's slots, 32 after a known SSD, while its pool runs `--io-threads`
  workers, 8 say: the summary showed 24 slots idle for the whole phase.
  `pdedupe_begin()` takes the pool's thread count (`dd.workers`), and in
  that phase the rows and the summary cover that many slots, the bar 8
  cells: every slot no worker holds counts as idle, and a pool whose slots
  are not all registered yet (no scan came first) is its full size from the
  first frame. Workers claim the lowest idle slot, so at most that many are
  busy; if more ever were, they would all count.
- Each frame reads every slot's status and sizes once and sorts and draws from
  that snapshot, so a line's place and its contents agree.
- **No number.** A slot number (the slot's index, once the pid) said nothing
  about the file, so a line starts with its status word.
- The **status word**, then **two spaces**, then the path. The words are the
  summary's (`summary_word()`), so a line and the summary name a state the
  same way: `hash`, `dedupe`, `map`, `lock`, `commit`, `idle`. The word is
  left-padded to the widest (`commit`, `dedupe`: 6) so the paths line up.
- Per-status trailing content:
  - `map` / `lock` / `commit` — `(size: <S>)`, before the first byte.
  - `hash` / `dedupe` — `<done>/<total> (<pct>%)`, the percent with two
    decimals and no zero padding (`(0.00%)`, not `(00.00%)`): the path before
    it has no fixed width, so nothing after it lines up anyway.
  - `idle` — nothing after the word.
- **Colour** (per §7): the status word takes its per-state colour (`idle` dim
  gray); the path is default foreground; the trailing metrics are coloured so
  the numbers stand out from the path.
- Path ellipsizing, control-byte sanitising, and the 80-column fallback for
  zero-width ptys are kept exactly as they are (`ellipsize_path`,
  `sanitize_ctrl`). The metrics on the right stay visible; the path's middle is
  shortened to fit. (Colour is added with SGR escapes that occupy zero columns, so
  the width budget is unchanged.)

**Summary line**, always, right under the worker lines, over all N slots
(whether they got a line or not):

```
⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣶⣶⣶⣶⣀···  busy  91% · 24 hash ·  4 map ·  1 lock ·  0 commit ·  3 idle
```

- From column 0, under the rows' status words, the **bar**: one cell per slot,
  grouped by state into contiguous blocks in a fixed order: `hashing`,
  `deduping`, `mapping`, `wait lock`, `commit`, `idle`. Each state has its
  own dot density, in its colour: `hashing` and `deduping` full `⣿`, `mapping`
  `⣶`, `commit` `⣤`, `wait lock` `⣀`, idle the empty dot `·`. The shape alone
  tells the states apart, for readers who cannot tell the colours apart (blue
  mapping and magenta commit for red-blindness, blue and cyan for
  blue-blindness) and on themes that remap them. The bar shows
  where the workers' time goes, not how far each file is. At most 64 cells
  (`SUMMARY_BAR_MAX`); more slots end the bar in a dim `…`.
- Then `busy NNN%`: the share of slots that are not idle (a `wait lock` is
  busy: the worker holds a file), rounded, padded to three digits. It is
  taken from the counts shown, so it is what a reader gets dividing them.
- Then the count per state over all slots, in the bar's order, separated by
  ` · `, each padded to the digits of the slot count (two for 32 slots).
  The words are short, and the rows use the same: `hash`, `dedupe`, `map`,
  `lock`, `commit`, `idle`. With the longer words the rows had
  (`wait lock`), 80 columns held only the hashing and mapping counts beside
  a 32-slot bar; now the `lock` count fits too, the one that shows workers
  blocked on the hashfile.
- **Every field stays at its column from frame to frame.** Each phase lists a
  fixed set of states, a zero count included (dim): the scan `hashing`,
  `mapping`, `wait lock`, `commit`, `idle`; the dedupe phase `deduping`,
  `wait lock`, `commit`, `idle` (the states its workers take). With the
  padding, a count going from 9 to 10 or the share from 99% to 100% moves
  nothing. A state outside the phase's set (no worker takes one) is listed
  only while a slot is in it. Only the blocks inside the bar move.
- **Smoothed.** On small files the workers pick up and finish files many
  times per frame, so one frame's counts jumped every redraw (and a per-file
  strip showed only its lowest level). Bar, busy share and counts are an
  exponential moving average per state, `s += a·(c − s)` with
  `a = 1 − e^(−dt/τ)`, τ = 1 s, `dt` the time since the last frame: frames are
  not evenly spaced (a message routed above the block redraws it too), and
  the time base makes two frames of `dt1` and `dt2` move the average as far
  as one of `dt1 + dt2`. The first frame of a phase starts at its raw counts;
  the average starts over when the slot count changes, on the scan's closing
  frame (every slot drained, under `✔ hashing`) and when the dedupe phase
  takes over the scan's block (`pdedupe_begin()`). A frame with every slot
  idle shows its counts but does not start the average: the dedupe phase
  draws frames before its workers start, and started there the summary read
  1 of 6 busy workers a second later.
- The averages become whole cells by largest remainder: each state's floor,
  then one more for the states with the largest remainders, ties in the
  fixed order (so equal remainders do not trade a cell between frames). The
  same cells are the printed counts, so the bar and the counts agree and add
  up to the slot count.
- Fields go most important first: the bar, the busy share, then the counts in
  the bar's order. On a narrow terminal the line drops whole fields from its
  end, so no count is cut in half, and the fields that fit keep the columns
  they have on a wide terminal; only a bar wider than the terminal is cut
  mid-way.
- Not a tty: one letter per busy cell, `h` hashing, `d` deduping, `m`
  mapping, `w` wait lock, `c` commit, and `-` for idle, as the stage bar
  falls back to `#` and `-`.
- **Short terminal** (#286): the summary always takes one row; the worker lines
  get what is left after it, the blank line, the stage line and the bar line
  (and one for the cursor), at most 8, possibly 0. A slot without a line is
  still counted in the summary.

Errors continue to pile up at the top (they're `pscan_printf`'d into scrollback,
above the live block) — unchanged.

## 4. Stage line

```
✔ scanning   ⠹ hashing   · dedupe   · done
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
   `process_duplicates()` loops over generation passes; each pass does: load
   identical files → dedupe whole-file dups → (optionally) load extent hashes +
   **block-level extent search** (`find_additional_dedupe` / `psearch`) → dedupe
   extents. That searching recurs *inside* the dedupe phase and interleaves with
   the actual deduping, so it can't be a clean separate stage before dedupe.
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
hashing   [⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣧···············]  62% · ETA ~1m20s · 12,340 / 20,000 files · 6.1 GiB / 9.8 GiB · 210.0 MiB/s
```
hashing  [⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣷·······················]  62%  ·  ETA ~1m20s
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
- **Constant-width stage-name prefix** so the bar never shifts horizontally as the
  stage changes: the stage name is left-padded to the width of the longest name
  (`scanning`, 8) plus two spaces, then the bar. `dedupe` renders as `dedupe  `
  (padded), so the `[` always lands in the same column. The prefix is drawn in the
  stage's accent colour.
- **Bar length**: fixed inner width of **40** cells. On a very narrow terminal it
  shrinks to fit, but the prefix stays constant.
- Percentage always shown, right after the bar. ETA shown only once measurable
  (`> 1s` elapsed and non-zero progress), formatted with `human_duration`.
  Percent/ETA sit to the *right* of the bar, so their varying length never moves
  the bar. The stage's numbers (§6) follow them on the same line.
- Every field after the bar is separated as the summary's are: two spaces
  before the first, a dim ` · ` before each later one. The indeterminate bar
  has no percent or ETA, so the numbers come first. On a narrow terminal the
  line drops whole fields from its end, as the summary does, so no number is
  cut in half (`put_fitted()` alone cut "· reclaimed 4.0 KiB" mid-word).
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
- **dedupe**: `512 / ~1,900 groups · batch 2/5 · reclaimed 3.4 GiB`
  - before the first group is done, what the phase is doing instead
    (`analyzing duplicates`, `checking for deleted files`, …);
  - while the per-pass block-level extent search runs, it appends here so the work
    is visible without a separate stage:
    `512 / ~1,900 groups · searching extents 4,200/9,800 · reclaimed 3.4 GiB`
  - while the per-pass block-level extent search runs, it appends here so the work
    is visible without a separate stage:
    `Deduping 512 / ~1,900 groups · searching extents 4.2k/9.8k · reclaimed 3.4 GiB`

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
| bold bright  | `1;97`    | the "done" numeric value in metrics; running stage word (bold on its accent) |

**Worker line:**
- status word → per state: `map` blue · `hash` cyan · `lock` yellow ·
  `commit` magenta · `dedupe` green · `idle` gray
- path → default foreground
- metrics `842.0 MiB/842.0 MiB (100.00%)` → the *done* size bold/bright; the `/`,
  the total size and the unit letters dim gray; the `(pct%)` in the status word's
  colour. So the numbers pop out from the path and the separators recede.

**Summary line** (§3):
- each bar cell → its state's colour (as the status word), drawn in its
  state's dot density (§3); an idle cell's `·` → gray
- `busy` → default foreground, its percentage bold/bright
- each count and its word (`18 hash`) → that state's colour, a zero count
  gray; the ` · ` separators → gray
- `NO_COLOR`: no colour; the dot densities alone tell the blocks apart
  (`hashing` and `deduping` share `⣿`: they never share a pool, the scan's
  workers hash, the dedupe's dedupe), and the counts name them.

**Stage line** (tri-state, per §4 table):
- not started → dim gray dot + gray word
- running → the stage's accent colour (scanning blue · hashing cyan · dedupe
  green), bold, with the spinner in the same colour
- finished → green tick + green word

**Progress bar** (§5):
- filled `⣿` + partial cell → current stage's accent colour
- empty `·` → dim gray
- `[` `]` brackets → default; prefix stage name → its accent colour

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
✔ scanning   ✔ hashing   ✔ dedupe   ✔ done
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
`dedupe_driver.c`, `find_dupes.c`, `run_dedupe.c` already exist and mostly
stay put.

- Add a single `enum stage { STAGE_SCAN, STAGE_HASH, STAGE_DEDUPE, STAGE_DONE }`
  with a per-stage state (`pending/running/done`) array, advanced by the existing
  lifecycle hooks (`pscan_finish_listing`, `pscan_join`, `pdedupe_begin`,
  `pdedupe_end`). No new threads — the existing single printer thread renders all
  of it.
- Fold `print_scan_progress` / `print_dedupe_progress` / the standalone
  `psearch_progress_thread` bar into **one** renderer: blank, stage line,
  worker lines, summary, the bar with the stage's numbers. `psearch` stops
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
- New rendering: the stage line, the braille block bar (constant-width stage
  prefix, colours), and the indeterminate (pulsing) bar for the
  pre-listing-complete window.

## 12. Resolved from review

- **Layout / stages**: blank, 4-stage line (`scanning hashing dedupe done`),
  worker lines, summary, stage-prefixed bar with the stage's numbers on the
  same line. Grouping / block-level extent search folded into the dedupe
  stage's numbers.
- **Worker lines**: no number, the summary's short status word, a
  constant-width status column.
- **Progress bar**: constant-width stage-name prefix, 40-cell braille bar with the
  `BAR_SUB` ramp, `[` `]` brackets, dim-gray empty dots.
- **Spinner**: braille cycle.
- **Colour**: applied generously with per-role meaning (§7); `NO_COLOR`/non-tty
  suppress it.

Nothing outstanding blocks implementation. The only soft spot is the exact SGR
codes in §7 — a first pass to eyeball in a real terminal, easy to tweak.
