---
paths:
  - "src/priority.{c,h}"
  - "tests/unit/test_priority.c"
  - "tests/unit/tu_priority.c"
  - "tests/integration/test_priority.py"
  - "systemd/oans@.service"
---

# The run's priority (`--priority`)

- A scan lowers itself to what `systemd/oans@.service` sets: nice 19 and the idle I/O class. `priority.c` (platform) holds only the syscalls (`priority_lower()`) and the text (`priority_describe()`); `main()`'s `set_priority()` (`oans.c`) decides, prints the failure and the `-v` line with the option name, like `storage.c` and its caller. The flag is `run_request.normal_priority`, which only `main()` reads.
- `main()` calls it after `run_hashfile_mode()`, before `open_scan()` and the first thread. `setpriority(PRIO_PROCESS, 0)` and `ioprio_set(IOPRIO_WHO_PROCESS, 0)` act on the calling thread only, and `clone()` copies both, so walkers, csum workers, GLib pool threads and dedupe workers inherit them; a thread started before the call keeps the old priority. `test_priority.py` checks every thread mid-hash.
- The report modes (`-L`, `-R`, `--stats`, `--history`, `--json`, `--prune-block-hashes`) keep the inherited priority and print no `Priority:` line: they start no thread and the user waits on them.
- Not `SCHED_IDLE`: a dedupe worker inside `FIDEDUPERANGE` holds both inodes' btrfs locks, and a thread that gets no CPU while it holds them stalls every process waiting on those inodes. Nice 19 still gets a share of the CPU. The idle I/O class has the same shape but bounded: BFQ serves it at least every 200 ms (`BFQ_CL_IDLE_TIMEOUT`), mq-deadline ages it after `prio_aging_expire` (10 s); with the `none` scheduler (NVMe's usual) and kyber it is ignored. Nice ranks only within a cgroup: with the cgroup v2 CPU controller on, a run in a terminal scope competes with other scopes at full weight. Do not promise that a run never slows interactive work.
- Both targets are the floor, so `priority_lower()` sets them unconditionally and cannot raise anything. A target above the floor would need a "never raise" check again: any process may move its own I/O class from idle up to best-effort, so a run under `ionice -c3` could raise itself, and as root a raise would undo an admin's `nice`/`ionice` or the unit's lines.
- Per invocation, like `--io-threads`, and not in `struct options`, so the stored scan config never sees it.
- A failure to lower is not an error: the run goes on and `-v` says why (both calls are tried; the errno of the last failure is returned).
- Unit tests run in `in_child()`: a lowered nice cannot be raised back without `CAP_SYS_NICE`, so lowering the suite's own process would leave every later test at nice 19. A suite started at nice 19 prints a skip line for the nice half of the lowering test; a kernel before 6.5 refuses the hint-bit case (`EINVAL`) and skips it.
- `test_priority.py`'s stop uses one file and `--io-threads=1`: every csum worker that reaches `DUPEREMOVE_CHECKPOINT_PAUSE`'s checkpoint stops the run again, and with two workers one `SIGCONT` left it stopped for good.
