// rstattest: verification program for the process runtime statistics module.
//
//   rstattest        fast tests (~20-30 s)
//   rstattest wrap   only the ring-buffer wraparound test (needs ~70 s of
//                    kernel uptime, so it waits if the system is young)
//   rstattest all    fast tests followed by the wraparound test
//
// Units: cpu_cycles are `time` CSR units; one timer tick is 1,000,000 units
// (0.1 s) on QEMU virt.
#include "kernel/types.h"
#include "kernel/pstat.h"
#include "user/user.h"

#define TICK_UNITS 1000000UL
#define ST_RUNNABLE 3
#define ST_RUNNING 4
#define ST_ZOMBIE 5
#define MAX_HARTS 8UL // NCPU; upper bound used for plausibility checks

// Static buffers keep the 4 KB user stack small.
static struct proc_rstat entries[RSTAT_MAX_PROCS];
static struct sys_rstat_summary summary;
static struct rstat_sample hist[STAT_HIST_LEN];
static struct rstat_sample hist_small[4];

static int
fail(char *msg)
{
  printf("  check failed: %s\n", msg);
  return -1;
}

#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (!(cond))                                                              \
      return fail(msg);                                                       \
  } while (0)

static int
snap(void)
{
  return getrstat(entries, &summary, RSTAT_MAX_PROCS);
}

static struct proc_rstat *
lookup(int n, int pid)
{
  int i;
  for (i = 0; i < n; i++)
    if (entries[i].pid == pid)
      return &entries[i];
  return 0;
}

static void
busy_work(int rounds)
{
  volatile uint64 x = 1;
  int i;
  for (i = 0; i < rounds; i++)
    x = x * 1664525 + 1013904223;
  if (x == 0)
    printf(" ");
}

// Spin in user mode until uptime() reaches end_tick.
static void
spin_until(int end_tick)
{
  volatile uint64 x = 1;
  while (uptime() < end_tick)
    x = x * 1664525 + 1013904223;
  if (x == 0)
    printf(" ");
}

static void
spin_forever(void)
{
  volatile uint64 x = 1;
  for (;;)
    x = x * 1664525 + 1013904223;
}

static void
reap_all(void)
{
  while (wait(0) >= 0)
    ;
}

// Poll until pid shows up as ZOMBIE (or timeout). Leaves the snapshot in
// entries/summary and returns the entry, or 0.
static struct proc_rstat *
wait_for_zombie(int pid, int max_ticks)
{
  int i, n;
  struct proc_rstat *p = 0;
  for (i = 0; i < max_ticks; i++) {
    n = snap();
    p = n > 0 ? lookup(n, pid) : 0;
    if (p && p->state == ST_ZOMBIE)
      return p;
    pause(1);
  }
  return 0;
}

// ---------------------------------------------------------------- tests

static int
test_monotonicity(void)
{
  int pid = getpid();
  struct proc_rstat first, *p;
  int n = snap();
  if (n < 0 || (p = lookup(n, pid)) == 0)
    return fail("own pid not listed");
  first = *p;
  busy_work(500000);
  n = snap();
  p = lookup(n, pid);
  CHECK(p != 0, "own pid vanished");
  CHECK(p->cpu_cycles > first.cpu_cycles, "cycles did not grow");
  CHECK(p->sched_count >= first.sched_count, "dispatch count went down");
  printf("PASS: runtime counters increase after CPU work\n");
  return 0;
}

static int
test_cpu_vs_sleep(void)
{
  int cpu_pid, sleep_pid, n;
  struct proc_rstat *cpu, *slp;

  cpu_pid = fork();
  if (cpu_pid < 0)
    return fail("fork");
  if (cpu_pid == 0) {
    busy_work(3000000);
    exit(0);
  }

  sleep_pid = fork();
  if (sleep_pid < 0) {
    reap_all();
    return fail("fork");
  }
  if (sleep_pid == 0) {
    pause(20);
    exit(0);
  }

  pause(40);
  n = snap();
  cpu = lookup(n, cpu_pid);
  slp = lookup(n, sleep_pid);
  if (cpu == 0 || slp == 0 || cpu->cpu_cycles <= slp->cpu_cycles) {
    reap_all();
    return fail("CPU-bound child did not exceed sleeping child");
  }
  reap_all();
  printf("PASS: CPU-bound child exceeds sleeping child\n");
  return 0;
}

static int
test_dispatch(void)
{
  int pid = getpid();
  struct proc_rstat before, *p;
  int n = snap();
  int i;
  if (n < 0 || (p = lookup(n, pid)) == 0)
    return fail("own pid not listed");
  before = *p;
  for (i = 0; i < 8; i++)
    pause(1);
  n = snap();
  p = lookup(n, pid);
  CHECK(p != 0, "own pid vanished");
  CHECK(p->sched_count > before.sched_count, "dispatch count did not grow");
  printf("PASS: dispatch count increases across sleeps\n");
  return 0;
}

static int
test_history(void)
{
  int n, i;
  pause(STAT_SAMPLE_INTERVAL * 3);
  n = getrhist(hist, STAT_HIST_LEN);
  CHECK(n >= 2, "fewer than 2 history samples");
  for (i = 1; i < n; i++)
    CHECK(hist[i].timestamp_ticks > hist[i - 1].timestamp_ticks,
          "timestamps not strictly increasing");
  printf("PASS: history timestamps advance chronologically\n");
  return 0;
}

// A spinning child must be seen RUNNABLE/RUNNING and its runtime must grow
// between two snapshots while it is still alive (live accounting, not just
// accounting at exit).
static int
test_live_accounting(void)
{
  struct proc_rstat first, *p;
  int pid, n, rc = 0;

  pid = fork();
  if (pid < 0)
    return fail("fork");
  if (pid == 0) {
    spin_forever();
    exit(0);
  }

  pause(3);
  n = snap();
  p = n > 0 ? lookup(n, pid) : 0;
  if (p == 0) {
    kill(pid);
    reap_all();
    return fail("spinning child not listed");
  }
  first = *p;
  pause(3);
  n = snap();
  p = n > 0 ? lookup(n, pid) : 0;

  if (p == 0)
    rc = fail("spinning child vanished");
  else if (first.state != ST_RUNNABLE && first.state != ST_RUNNING)
    rc = fail("first snapshot: child not RUNNABLE/RUNNING");
  else if (p->state != ST_RUNNABLE && p->state != ST_RUNNING)
    rc = fail("second snapshot: child not RUNNABLE/RUNNING");
  else if (first.cpu_cycles < TICK_UNITS / 10)
    rc = fail("child has < 10 ms runtime after 3 ticks of spinning");
  else if (p->cpu_cycles < first.cpu_cycles + TICK_UNITS / 10)
    rc = fail("live runtime grew < 10 ms over 3 ticks");
  else if (p->sched_count < first.sched_count)
    rc = fail("dispatch count went down");
  else if (p->ppid != getpid())
    rc = fail("ppid of child is not this process");

  kill(pid);
  reap_all();
  if (rc == 0)
    printf("PASS: live accounting of a running process\n");
  return rc;
}

// Runtime of an exited child is visible while it is a ZOMBIE, is bounded by
// wall time, survives in the monotonic busy accumulator after the child is
// reaped, and the slot disappears from the listing.
static int
test_exit_reap(void)
{
  uint64 b0, t0, t1, b1, c;
  uint64 active1;
  int pid, n, status = -1, rc = 0;
  struct proc_rstat *p;

  n = snap();
  CHECK(n > 0, "snapshot failed");
  b0 = summary.total_busy_cycles;
  t0 = summary.total_time_cycles;

  pid = fork();
  if (pid < 0)
    return fail("fork");
  if (pid == 0) {
    spin_until(uptime() + 5);
    exit(0);
  }

  p = wait_for_zombie(pid, 100);
  if (p == 0) {
    kill(pid);
    reap_all();
    return fail("child never became ZOMBIE");
  }
  c = p->cpu_cycles;
  b1 = summary.total_busy_cycles;
  t1 = summary.total_time_cycles;
  active1 = summary.active_count;

  if (p->ppid != getpid())
    rc = fail("zombie ppid is not this process");
  else if (p->sched_count < 1)
    rc = fail("zombie has zero dispatches");
  else if (c < 2 * TICK_UNITS)
    rc = fail("5-tick spinner has < 0.2 s of runtime");
  else if (c > t1 - t0)
    rc = fail("child runtime exceeds elapsed wall time");
  else if (b1 < b0 + c)
    rc = fail("busy accumulator did not include the child's runtime");
  if (rc < 0) {
    reap_all();
    return rc;
  }

  if (wait(&status) != pid || status != 0)
    return fail("wait did not return child pid with status 0");
  n = snap();
  CHECK(n > 0, "snapshot after reap failed");
  CHECK(lookup(n, pid) == 0, "reaped pid still listed");
  CHECK(summary.active_count + 1 == active1,
        "active_count did not drop by one after reap");
  CHECK(summary.total_busy_cycles >= b1, "busy accumulator went down");
  CHECK(summary.total_busy_cycles >= b0 + c,
        "reaped child's runtime was lost from the accumulator");
  printf("PASS: exit and reap keep cumulative busy time\n");
  return 0;
}

// History deltas must account for a child that ran and was reaped between
// samples (the old live-process-sum delta lost this), and no delta may be
// absurd.
static int
test_history_deltas(void)
{
  uint64 t_prev = 0, tstart, tend, c, sum = 0, bound;
  int pid, n, i, cnt = 0;
  struct proc_rstat *p;

  n = snap();
  CHECK(n > 0, "snapshot failed");
  tstart = summary.total_time_cycles;
  n = getrhist(hist, STAT_HIST_LEN);
  CHECK(n >= 0, "getrhist failed");
  if (n > 0)
    t_prev = hist[n - 1].timestamp_ticks;

  pid = fork();
  if (pid < 0)
    return fail("fork");
  if (pid == 0) {
    spin_until(uptime() + 30);
    exit(0);
  }
  p = wait_for_zombie(pid, 150);
  if (p == 0) {
    kill(pid);
    reap_all();
    return fail("child never became ZOMBIE");
  }
  c = p->cpu_cycles;
  if (wait(0) != pid)
    return fail("wait");

  // at least two samples must be taken after the child was reaped
  pause(STAT_SAMPLE_INTERVAL * 2 + 2);
  n = getrhist(hist, STAT_HIST_LEN);
  CHECK(n >= 2, "getrhist returned too few samples");
  CHECK(snap() > 0, "snapshot failed");
  tend = summary.total_time_cycles;
  bound = MAX_HARTS * (tend - tstart + 3 * STAT_SAMPLE_INTERVAL * TICK_UNITS);

  for (i = 0; i < n; i++) {
    CHECK(hist[i].delta_busy_cycles <=
              MAX_HARTS * 3 * STAT_SAMPLE_INTERVAL * TICK_UNITS,
          "implausibly large per-sample delta (underflow?)");
    CHECK(hist[i].runnable_count <= NPROC, "runnable_count > NPROC");
    if (hist[i].timestamp_ticks > t_prev) {
      sum += hist[i].delta_busy_cycles;
      cnt++;
    }
  }
  CHECK(cnt >= 2, "fewer than 2 new samples after fork");
  CHECK(c >= 20 * TICK_UNITS / 2, "30-tick spinner has < 1 s of runtime");
  CHECK(sum >= c, "history deltas lost the exited child's runtime");
  CHECK(sum <= bound, "history deltas exceed ncpu * elapsed wall time");
  printf("PASS: history deltas include exited processes\n");
  return 0;
}

// Truncated snapshots must be reported, and bad arguments rejected.
static int
test_truncation_and_args(void)
{
  int n;

  n = getrstat(entries, &summary, 1);
  CHECK(n == 1, "max_procs=1 should return exactly 1 entry");
  CHECK(summary.returned_count == 1, "returned_count != 1");
  CHECK(summary.active_count >= 2, "expected at least init and this process");
  CHECK(summary.truncated == 1, "truncated flag not set");

  n = snap();
  CHECK(n > 0, "full snapshot failed");
  CHECK(summary.truncated == 0, "full snapshot reported truncation");
  CHECK(summary.returned_count == (uint64)n, "returned_count != return value");
  CHECK(summary.active_count == (uint64)n, "active_count != entries");

  CHECK(getrstat(entries, &summary, 0) == -1, "max_procs=0 accepted");
  CHECK(getrstat(entries, &summary, -1) == -1, "max_procs=-1 accepted");
  CHECK(getrstat(entries, &summary, RSTAT_MAX_PROCS + 1) == -1,
        "max_procs>NPROC accepted");
  CHECK(getrstat(0, &summary, 4) == -1, "null procs pointer accepted");
  CHECK(getrstat(entries, 0, 4) == -1, "null summary pointer accepted");
  CHECK(getrstat((struct proc_rstat *)(1UL << 38), &summary, 4) == -1,
        "out-of-range procs pointer accepted");
  CHECK(getrstat(entries, (struct sys_rstat_summary *)(1UL << 38), 4) == -1,
        "out-of-range summary pointer accepted");

  CHECK(getrhist(hist, 0) == 0, "getrhist(max=0) should return 0");
  CHECK(getrhist(hist, -1) == -1, "getrhist(max=-1) accepted");
  CHECK(getrhist(hist, STAT_HIST_LEN + 1) == -1, "getrhist(max>64) accepted");
  CHECK(getrhist(0, 4) == -1, "getrhist null pointer accepted");
  CHECK(getrhist((struct rstat_sample *)(1UL << 38), 4) == -1,
        "getrhist out-of-range pointer accepted");
  printf("PASS: truncation reporting and argument validation\n");
  return 0;
}

// Body of a concurrent reader child. Returns 0 or a distinct error code.
static int
reader_body(void)
{
  uint64 last_busy = 0, last_cyc = 0;
  int me = getpid();
  int j, i, n, h;
  struct proc_rstat *p;

  for (j = 0; j < 40; j++) {
    n = snap();
    if (n <= 0)
      return 1;
    if (summary.truncated || summary.returned_count != (uint64)n ||
        summary.active_count < (uint64)n)
      return 2;
    if (summary.total_busy_cycles < last_busy)
      return 3;
    last_busy = summary.total_busy_cycles;
    p = lookup(n, me);
    if (p == 0)
      return 4;
    if (p->cpu_cycles < last_cyc)
      return 5;
    last_cyc = p->cpu_cycles;
    if (p->ppid <= 0)
      return 6;
    h = getrhist(hist, STAT_HIST_LEN);
    if (h < 0)
      return 7;
    for (i = 1; i < h; i++)
      if (hist[i].timestamp_ticks <= hist[i - 1].timestamp_ticks)
        return 8;
    if (j % 4 == 0)
      pause(1);
  }
  return 0;
}

// Three readers hammer getrstat/getrhist while one child churns fork/exit/
// reap and one child hogs a CPU. Every child validates its own results.
static int
test_concurrency(void)
{
  int i, pid, status, bad = 0, code = 0;
  int hog_end = uptime() + 25;

  for (i = 0; i < 3; i++) {
    pid = fork();
    if (pid < 0) {
      reap_all();
      return fail("fork reader");
    }
    if (pid == 0)
      exit(reader_body());
  }

  pid = fork(); // churn: many short-lived children
  if (pid < 0) {
    reap_all();
    return fail("fork churn");
  }
  if (pid == 0) {
    for (i = 0; i < 20; i++) {
      int c = fork();
      if (c < 0)
        exit(20);
      if (c == 0)
        exit(0);
      if (wait(0) != c)
        exit(21);
    }
    exit(0);
  }

  pid = fork(); // hog: keeps a CPU busy for a bounded time
  if (pid < 0) {
    reap_all();
    return fail("fork hog");
  }
  if (pid == 0) {
    spin_until(hog_end);
    exit(0);
  }

  for (i = 0; i < 5; i++) {
    status = 0;
    if (wait(&status) < 0) {
      bad = 1;
    } else if (status != 0) {
      bad = 1;
      code = status;
    }
  }
  if (bad) {
    printf("  child exit status %d (readers: 1=snap 2=summary 3=busy "
           "monotonic 4=self missing 5=cycles monotonic 6=ppid 7=getrhist "
           "8=timestamps)\n", code);
    return fail("a concurrent child reported an error");
  }
  printf("PASS: concurrent statistics syscalls\n");
  return 0;
}

// Needs STAT_HIST_LEN * STAT_SAMPLE_INTERVAL ticks (+ margin) of uptime
// (about 70 s) so the 64-entry ring has wrapped at least once.
static int
test_ring_wrap(void)
{
  int need = (STAT_HIST_LEN + 6) * STAT_SAMPLE_INTERVAL;
  int n, n2, i;

  if (uptime() < need)
    printf("  waiting for uptime %d ticks (now %d), up to ~%d s...\n", need,
           uptime(), (need - uptime()) / 10 + 1);
  while (uptime() < need)
    pause(10);

  n = getrhist(hist, STAT_HIST_LEN);
  CHECK(n == STAT_HIST_LEN, "ring should be full (64 samples)");
  CHECK(hist[0].timestamp_ticks % STAT_SAMPLE_INTERVAL == 0,
        "timestamp not a multiple of the sample interval");
  for (i = 1; i < n; i++) {
    CHECK(hist[i].timestamp_ticks - hist[i - 1].timestamp_ticks ==
              STAT_SAMPLE_INTERVAL,
          "wrapped ring is not chronological / has a gap");
    CHECK(hist[i].delta_busy_cycles <=
              MAX_HARTS * 3 * STAT_SAMPLE_INTERVAL * TICK_UNITS,
          "implausibly large per-sample delta");
  }
  CHECK(hist[n - 1].timestamp_ticks >=
            (uint64)STAT_HIST_LEN * STAT_SAMPLE_INTERVAL,
        "newest timestamp implies the ring cannot have wrapped");

  // asking for fewer samples returns the NEWEST ones, still chronological
  n2 = getrhist(hist_small, 4);
  CHECK(n2 == 4, "getrhist(4) should return 4 samples");
  for (i = 1; i < n2; i++)
    CHECK(hist_small[i].timestamp_ticks - hist_small[i - 1].timestamp_ticks ==
              STAT_SAMPLE_INTERVAL,
          "partial history not contiguous");
  CHECK(hist_small[3].timestamp_ticks >= hist[n - 1].timestamp_ticks,
        "partial history is not the newest samples");
  CHECK(hist_small[0].timestamp_ticks >= hist[n - 4].timestamp_ticks,
        "partial history starts too early");
  printf("PASS: history ring wraparound\n");
  return 0;
}

struct test {
  char *name;
  int (*fn)(void);
};

static struct test fast_tests[] = {
    {"monotonicity", test_monotonicity},
    {"CPU vs sleep", test_cpu_vs_sleep},
    {"dispatch counting", test_dispatch},
    {"history", test_history},
    {"live accounting", test_live_accounting},
    {"exit and reap", test_exit_reap},
    {"history deltas", test_history_deltas},
    {"truncation and argument checks", test_truncation_and_args},
    {"concurrency", test_concurrency},
};

int
main(int argc, char **argv)
{
  int run_fast = 1, run_wrap = 0;
  int i;

  if (argc == 2 && strcmp(argv[1], "wrap") == 0) {
    run_fast = 0;
    run_wrap = 1;
  } else if (argc == 2 && strcmp(argv[1], "all") == 0) {
    run_wrap = 1;
  } else if (argc != 1) {
    printf("Usage: rstattest [wrap|all]\n");
    exit(1);
  }

  printf("Runtime statistics verification\n");
  if (run_fast) {
    for (i = 0; i < (int)(sizeof(fast_tests) / sizeof(fast_tests[0])); i++) {
      if (fast_tests[i].fn() < 0) {
        printf("FAIL: %s\n", fast_tests[i].name);
        exit(1);
      }
    }
  }
  if (run_wrap && test_ring_wrap() < 0) {
    printf("FAIL: ring wraparound\n");
    exit(1);
  }
  printf("ALL RUNTIME STATISTICS TESTS PASSED\n");
  exit(0);
}
