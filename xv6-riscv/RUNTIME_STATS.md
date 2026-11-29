# Process Runtime Statistics (xv6-riscv)

This branch adds per-process runtime tracking, a kernel history ring buffer,
two system calls, the `pstat` user command, and the `rstattest` verification
program.

## Build and run

From the `xv6-riscv` directory in the Linux/WSL development environment:

```sh
make clean            # required after this revision: kernel/pstat.h changed
make qemu CPUS=1
```

At the xv6 shell:

```sh
pstat
pstat -s
pstat -c <pid1> <pid2>
pstat -w 20 5
pstat -h
rstattest            # fast tests
rstattest wrap       # ring wraparound test (needs ~70 s of uptime)
rstattest all        # fast tests + wraparound
usertests -q         # regression suite for the scheduler/trap changes
```

Then quit QEMU (Ctrl-A X) and repeat with `make qemu CPUS=3`.

## Units

`cpu_cycles` are `time` CSR units, not the hardware `cycle` CSR. On QEMU virt
the timer is 10 MHz: 10,000 units per ms and 1,000,000 units per timer tick
(0.1 s). `user/pstat.c` converts with `to_ms()` using that constant; change it
for other platforms. Each dispatch interval runs from just before `swtch` into
the process until `swtch` returns to the scheduler, so it includes the
process's kernel-mode time and the context-switch overhead, and any interrupt
work done on its behalf.

`cpu_ticks` counts timer interrupts that land while the process is RUNNING.
It is a sampling statistic: a process that runs only briefly between timer
interrupts can be under-counted. `cpu_cycles` is the accurate metric.

## What the CPU% column means

* `pstat` / `pstat -s`: `CPU% = process cpu_cycles / system uptime`, where
  uptime is the wall clock of ONE CPU (`time` CSR since boot). It is a share
  of a single CPU over the whole uptime, not over the process's own lifetime,
  so young processes look small.
* `pstat -w`: `CPU% = delta cpu_cycles / interval wall time`, again relative
  to one CPU.
* On a multi-core system the column is NOT normalised by the number of CPUs.
  A single process cannot exceed about 100%, but the column can sum to
  `ncpus * 100%`. The kernel does not export the CPU count.

## History (`pstat -h`, `getrhist`)

Hart 0 records a sample every `STAT_SAMPLE_INTERVAL` (10) ticks into a ring of
`STAT_HIST_LEN` (64) entries, so the ring covers about 64 s.

* `delta_busy_cycles` is the growth of a global, monotonically increasing
  accumulator (`rstat_busy_total` in `kernel/proc.c`) between two samples. The
  scheduler adds every completed dispatch interval of every CPU to it, so work
  done by processes that have since exited and been reaped is retained. It is
  a sum over all CPUs and can reach `ncpus * interval`.
* A dispatch still in flight when a sample is taken is counted in the next
  sample (at most about one timer tick of lag per CPU).
* The first sample's delta covers everything since boot.
* If fewer samples are requested than exist, the newest samples are returned,
  oldest first.

## Truncated snapshots

`getrstat(procs, summary, max_procs)` returns the number of entries copied.
If more processes are active than `max_procs`, the first `max_procs` slots are
copied and the summary reports it:

* `active_count`  all non-UNUSED processes
* `returned_count` entries copied
* `truncated`      1 if `returned_count < active_count`

Totals, max and min in the summary always describe all active processes.
`total_proc_cycles` sums live processes only and drops when a process is
reaped; `total_busy_cycles` is the monotonic accumulator. `pstat` prints a
warning when a snapshot is truncated.

## Locking

* Per-process counters: protected by `p->lock`, updated in `scheduler()`.
* `rstat_busy_total`: atomic add in `scheduler()`, atomic load elsewhere.
* History ring and `rstat_last_total`: protected by `statlock`.
* `rstat_snapshot_proc()` acquires `wait_lock` then `p->lock` (the order used
  by `kexit`/`kwait`) so that `p->parent->pid` is read safely; no spinlock is
  held across `copyout`.
* `record_rstat_sample()` never nests locks; `statlock` is taken after all
  `p->lock`s are released.
* `sys_getrhist` builds its snapshot in a `kalloc()`'d page (2560 bytes would
  use over half of the 4 KB kernel stack).

## Known limitations

* A `getrstat` snapshot is not atomic across processes; values are read slot
  by slot.
* The timer-interrupt sampler on hart 0 scans all 64 proc locks with
  interrupts off, and its cost is charged to whichever process it interrupts.
* `time` CSR synchronisation across harts is assumed (true on QEMU virt).
* `ticks` is read without `tickslock` in a few places (aligned 32-bit read).
* `^P` (`procdump`) does not print the new statistics.
* `sys_getrhist` can fail with -1 if `kalloc()` is out of memory.

The QEMU test suite must be run in the target Linux/WSL environment. A host
without the RISC-V GCC/binutils toolchain and `qemu-system-riscv64` cannot
perform the final kernel build or runtime verification.
