---
paths:
  - "src/priority.{c,h}"
  - "tests/unit/test_priority.c"
  - "tests/unit/tu_priority.c"
  - "tests/integration/test_priority.py"
  - "systemd/oans@.service"
---

# The run's priority (`--priority`)

- Every run lowers itself to what `systemd/oans@.service` sets: nice 19 and the idle I/O class (`priority_apply()`, `priority.c`, platform layer). `--priority=normal` keeps the inherited values; the default is `low`.
- `main()` calls it right after `cli_parse()`, before the first thread. `setpriority(PRIO_PROCESS, 0)` and `ioprio_set(IOPRIO_WHO_PROCESS, 0)` act on the calling thread only, and `clone()` copies both, so walkers, csum workers, GLib pool threads and dedupe workers inherit them. A thread started before the call keeps the old priority: keep it ahead of anything that starts one. Checked on a run stopped mid-hash (`test_priority.py` reads `/proc/<pid>/task/*/stat` and `ionice -p` per thread) and by sampling a `-d` run: every thread at 19/idle, and at the caller's values with `--priority=normal`.
- Not `SCHED_IDLE`: a dedupe worker inside `FIDEDUPERANGE` holds both inodes' btrfs locks, and a thread that gets no CPU while it holds them stalls every process waiting on those inodes. Nice 19 still gets a share of the CPU. The idle I/O class has the same shape but bounded: BFQ serves it at least every 200 ms (`BFQ_CL_IDLE_TIMEOUT`), mq-deadline ages it after `prio_aging_expire` (10 s); with the `none` scheduler (NVMe's usual) and kyber it is ignored. Nice ranks only within a cgroup: with the cgroup v2 CPU controller on, a run in a terminal scope competes with other scopes at full weight. Do not promise that a run never slows interactive work.
- Never raise: each value is set only when above the target (nice below 19, class not idle). Raising nice or to realtime needs `CAP_SYS_NICE`, but any process may move its own I/O class from idle up to best-effort, so a non-root run under `ionice -c3` could raise itself; as root a raise would undo an admin's `nice`/`ionice` or the unit's lines. With the targets at the minimum the check shows mainly in `struct priority_change` and the `-v` line ("as inherited"); it guards a later target that is not the minimum.
- Per invocation, like `--io-threads`: `config_to_stored()` leaves it out, and it is applied before the replay, so a replay neither stores nor changes it (`test_config_the_stored_scan_config_round_trips`).
- A failure to lower is not an error: the run goes on and `-v` says why. `-v` always prints the priority used, in report modes too (`--json -v` already printed a verbose line ahead of the JSON).
- Unit tests run in `in_child()`: a lowered nice cannot be raised back without `CAP_SYS_NICE`, so lowering the suite's own process would leave every later test at nice 19. A suite started at nice 19 and idle prints a skip line for the lowering test.
- `test_priority.py`'s stop uses one file and `--io-threads=1`: every csum worker that reaches `DUPEREMOVE_CHECKPOINT_PAUSE`'s checkpoint stops the run again, and with two workers one `SIGCONT` left it stopped for good.
