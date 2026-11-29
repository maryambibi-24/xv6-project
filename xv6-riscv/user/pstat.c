#include "kernel/types.h"
#include "kernel/pstat.h"
#include "user/user.h"

/*
 * Units and percentages
 * ---------------------
 * cpu_cycles are `time` CSR units (10,000 per ms on QEMU virt; to_ms() below
 * hard-codes that). They are measured per dispatch interval, so they include
 * the process's kernel-mode time.
 *
 * CPU% in the table is   process_cpu_time / system_uptime   where uptime is
 * one CPU's wall clock. That is a share of ONE CPU over the WHOLE uptime:
 *   - it is not relative to the process's own lifetime (young processes
 *     look small), and
 *   - on a multi-core system the column can add up to ncpu * 100%.
 * In -w mode CPU% = delta_cpu_time / interval_wall_time, again of one CPU,
 * so a single process can never exceed ~100% but the column may sum to more.
 */
#define MAXP RSTAT_MAX_PROCS

static struct proc_rstat procs[MAXP];
static struct sys_rstat_summary summary;
static struct proc_rstat watch_before[MAXP];
static struct proc_rstat watch_after[MAXP];
// history buffer is static: 64 samples = 2560 bytes, too big for the 4 KB
// user stack alongside printf's frames.
static struct rstat_sample hist_buf[STAT_HIST_LEN];

static char *
state_name(int state)
{
  switch (state) {
  case 1: return "USED";
  case 2: return "SLEEP";
  case 3: return "READY";
  case 4: return "RUN";
  case 5: return "ZOMBIE";
  default: return "UNUSED";
  }
}

static uint64
to_ms(uint64 units)
{
  return units / 10000;
}

static void
print_percent(uint64 part, uint64 whole)
{
  uint64 scaled;
  if (whole == 0) {
    printf("0.00");
    return;
  }
  scaled = (part / whole) * 10000 + ((part % whole) * 10000) / whole;
  printf("%ld.", scaled / 100);
  if (scaled % 100 < 10)
    printf("0");
  printf("%ld", scaled % 100);
}

static int
snapshot(void)
{
  int n = getrstat(procs, &summary, MAXP);
  if (n < 0)
    printf("pstat: getrstat failed\n");
  return n;
}

static void
warn_if_truncated(struct sys_rstat_summary *sum)
{
  if (sum->truncated)
    printf("warning: truncated: showing %ld of %ld active processes\n",
           sum->returned_count, sum->active_count);
}

static void
show_table(int sorted)
{
  int n = snapshot();
  int i, j;
  if (n < 0)
    return;

  if (sorted) {
    for (i = 1; i < n; i++) {
      struct proc_rstat key = procs[i];
      j = i - 1;
      while (j >= 0 &&
             (procs[j].cpu_cycles < key.cpu_cycles ||
              (procs[j].cpu_cycles == key.cpu_cycles &&
               procs[j].sched_count < key.sched_count))) {
        procs[j + 1] = procs[j];
        j--;
      }
      procs[j + 1] = key;
    }
  }

  printf("PID PPID STATE  DISPATCHES TICKS TIME(ms) CPU%% NAME\n");
  for (i = 0; i < n; i++) {
    printf("%d %d %s %ld %ld %ld ", procs[i].pid, procs[i].ppid,
           state_name(procs[i].state), procs[i].sched_count,
           procs[i].cpu_ticks, to_ms(procs[i].cpu_cycles));
    print_percent(procs[i].cpu_cycles, summary.total_time_cycles);
    printf(" %s\n", procs[i].name);
  }

  printf("\nActive processes: %ld\n", summary.active_count);
  warn_if_truncated(&summary);
  printf("Total process CPU time: %ld ms\n",
         to_ms(summary.total_proc_cycles));
  printf("Cumulative busy time (incl. exited): %ld ms\n",
         to_ms(summary.total_busy_cycles));
  printf("Total dispatches: %ld\n", summary.total_sched_count);
  if (summary.active_count)
    printf("Average runtime/process: %ld ms\n",
           to_ms(summary.total_proc_cycles / summary.active_count));
  if (summary.max_pid >= 0)
    printf("Highest CPU: PID %d (%s), %ld ms\n", summary.max_pid,
           summary.max_name, to_ms(summary.max_cycles));
  if (summary.min_pid >= 0)
    printf("Lowest CPU: PID %d (%s), %ld ms\n", summary.min_pid,
           summary.min_name, to_ms(summary.min_cycles));
}

static struct proc_rstat *
find_pid(int n, int pid)
{
  int i;
  for (i = 0; i < n; i++)
    if (procs[i].pid == pid)
      return &procs[i];
  return 0;
}

// Print "<pid X> used N.NNx more CPU time" for hi >= lo > 0.
static void
print_ratio(int pid, uint64 hi, uint64 lo)
{
  uint64 frac = ((hi % lo) * 100) / lo;
  printf("PID %d used %ld.", pid, hi / lo);
  if (frac < 10)
    printf("0");
  printf("%ldx more CPU time\n", frac);
}

static void
compare_pids(int pid1, int pid2)
{
  struct proc_rstat a, b;
  struct proc_rstat *pa, *pb;
  int n = snapshot();
  uint64 diff;
  if (n < 0)
    return;
  warn_if_truncated(&summary);
  pa = find_pid(n, pid1);
  if (pa == 0) {
    printf("PID %d not found\n", pid1);
    return;
  }
  a = *pa;
  pb = find_pid(n, pid2);
  if (pb == 0) {
    printf("PID %d not found\n", pid2);
    return;
  }
  b = *pb;

  printf("PID %d: %ld ms, %ld ticks, %ld dispatches\n",
         a.pid, to_ms(a.cpu_cycles), a.cpu_ticks, a.sched_count);
  printf("PID %d: %ld ms, %ld ticks, %ld dispatches\n",
         b.pid, to_ms(b.cpu_cycles), b.cpu_ticks, b.sched_count);
  diff = a.cpu_cycles > b.cpu_cycles ?
         a.cpu_cycles - b.cpu_cycles : b.cpu_cycles - a.cpu_cycles;
  printf("Runtime difference: %ld ms\n", to_ms(diff));
  if (a.cpu_cycles == 0 && b.cpu_cycles == 0)
    printf("Both PIDs used zero CPU time\n");
  else if (a.cpu_cycles == b.cpu_cycles)
    printf("Both PIDs used equal CPU time\n");
  else if (a.cpu_cycles > b.cpu_cycles) {
    if (b.cpu_cycles)
      print_ratio(a.pid, a.cpu_cycles, b.cpu_cycles);
    else
      printf("PID %d used zero CPU time\n", b.pid);
  } else {
    if (a.cpu_cycles)
      print_ratio(b.pid, b.cpu_cycles, a.cpu_cycles);
    else
      printf("PID %d used zero CPU time\n", a.pid);
  }
  printf("Dispatch difference: %ld\n",
         a.sched_count > b.sched_count ?
         a.sched_count - b.sched_count : b.sched_count - a.sched_count);
  printf("Average slice: PID %d = %ld units, PID %d = %ld units\n",
         a.pid, a.sched_count ? a.cpu_cycles / a.sched_count : 0,
         b.pid, b.sched_count ? b.cpu_cycles / b.sched_count : 0);
}

static void
watch_mode(int interval, int count)
{
  struct proc_rstat *before = watch_before;
  struct proc_rstat *after = watch_after;
  struct sys_rstat_summary oldsum, newsum;
  int oldn, newn, round, i, j;
  uint64 interval_elapsed;

  oldn = getrstat(before, &oldsum, MAXP);
  if (oldn < 0)
    return;
  for (round = 0; round < count; round++) {
    pause(interval);
    newn = getrstat(after, &newsum, MAXP);
    if (newn < 0)
      return;
    if (newsum.truncated)
      warn_if_truncated(&newsum);
    interval_elapsed = newsum.total_time_cycles > oldsum.total_time_cycles ?
                       newsum.total_time_cycles - oldsum.total_time_cycles : 0;
    printf("\nInterval %d\nPID DELTA(ms) DELTA_DISPATCH CPU%% NAME\n",
           round + 1);
    int matched = 0;
    for (i = 0; i < newn; i++) {
      for (j = 0; j < oldn; j++)
        if (after[i].pid == before[j].pid &&
            after[i].create_ticks == before[j].create_ticks)
          break;
      if (j < oldn) {
        matched++;
        uint64 dc = after[i].cpu_cycles >= before[j].cpu_cycles ?
                    after[i].cpu_cycles - before[j].cpu_cycles : 0;
        uint64 ds = after[i].sched_count >= before[j].sched_count ?
                    after[i].sched_count - before[j].sched_count : 0;
        printf("%d %ld %ld ", after[i].pid, to_ms(dc), ds);
        print_percent(dc, interval_elapsed);
        printf(" %s\n", after[i].name);
      }
    }
    // processes present in only one snapshot cannot get a delta
    printf("(%d new, %d exited during interval)\n", newn - matched,
           oldn - matched);
    oldn = newn;
    oldsum = newsum;
    for (i = 0; i < newn; i++)
      before[i] = after[i];
  }
}

static void
history_mode(void)
{
  int n = getrhist(hist_buf, STAT_HIST_LEN);
  int i;
  if (n < 0) {
    printf("pstat: getrhist failed\n");
    return;
  }
  printf("TICK DELTA_CPU(ms) RUNNABLE TOP_PID TOP_CPU(ms)\n");
  for (i = 0; i < n; i++)
    printf("%ld %ld %ld %d %ld\n", hist_buf[i].timestamp_ticks,
           to_ms(hist_buf[i].delta_busy_cycles),
           hist_buf[i].runnable_count, hist_buf[i].top_pid,
           to_ms(hist_buf[i].top_cycles));
}

int
main(int argc, char **argv)
{
  if (argc == 1) {
    show_table(0);
  } else if (argc == 2 && strcmp(argv[1], "-s") == 0) {
    show_table(1);
  } else if (argc == 2 && strcmp(argv[1], "-h") == 0) {
    history_mode();
  } else if (argc == 4 && strcmp(argv[1], "-c") == 0) {
    compare_pids(atoi(argv[2]), atoi(argv[3]));
  } else if (argc == 4 && strcmp(argv[1], "-w") == 0) {
    int interval = atoi(argv[2]);
    int count = atoi(argv[3]);
    if (interval < 1 || count < 1)
      printf("Usage: pstat -w interval_ticks count\n");
    else
      watch_mode(interval, count);
  } else {
    printf("Usage: pstat [-s] | [-c pid1 pid2] | [-w interval count] | [-h]\n");
  }
  exit(0);
}
