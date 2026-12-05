#include "kernel/types.h"
#include "kernel/sleepstat.h"
#include "user/user.h"

#define MAXP SLEEP_MAX_PROCS

static struct proc_sleep_stat procs[MAXP];
static struct sys_sleep_summary summary;
static struct sleep_event history[SLEEP_HIST_LEN];
static struct proc_sleep_stat watch_before[MAXP];
static struct proc_sleep_stat watch_after[MAXP];

static char *
state_name(int state)
{
  switch(state) {
  case 1: return "USED";
  case 2: return "SLEEP";
  case 3: return "READY";
  case 4: return "RUN";
  case 5: return "ZOMBIE";
  default: return "UNUSED";
  }
}

static char *
event_name(int event_type)
{
  if(event_type == SLEEP_EVT_SLEEP)
    return "SLEEP";
  if(event_type == SLEEP_EVT_WAKEUP)
    return "WAKEUP";
  if(event_type == SLEEP_EVT_KILLWAKE)
    return "KILLWK";
  return "?";
}

static uint64
to_ms(uint64 cycles)
{
  return cycles / 10000;
}

static int
snapshot(void)
{
  int n = getsleepstat(procs, &summary, MAXP);
  if(n < 0)
    printf("sleepmon: getsleepstat failed\n");
  return n;
}

static struct proc_sleep_stat *
find_pid(int n, int pid)
{
  int i;
  for(i = 0; i < n; i++)
    if(procs[i].pid == pid)
      return &procs[i];
  return 0;
}

static void
print_summary(void)
{
  printf("\nActive processes: %d\n", summary.active_count);
  printf("Currently sleeping: %d\n", summary.sleeping_now);
  printf("Total sleeps: %ld, wakeups: %ld\n",
         summary.total_sleeps, summary.total_wakeups);
  if(summary.freq_pid >= 0)
    printf("Most frequent sleeper: PID %d (%s), %ld sleeps\n",
           summary.freq_pid, summary.freq_name, summary.freq_sleep_count);
  if(summary.longest_pid >= 0)
    printf("Longest sleeper: PID %d (%s), %ld ms\n",
           summary.longest_pid, summary.longest_name,
           to_ms(summary.longest_sleep_cycles));
}

static void
default_mode(void)
{
  int n = snapshot(), i;
  if(n < 0)
    return;
  printf("PID STATE SLEEPS WAKEUPS TOTAL_SLP(ms) AVG_SLP(ms) MAX_SLP(ms) CUR_SLP(ms) NAME\n");
  for(i = 0; i < n; i++) {
    uint64 avg = procs[i].sleep_count ?
                 procs[i].total_sleep_cycles / procs[i].sleep_count : 0;
    printf("%d %s %ld %ld %ld %ld %ld %ld %s\n",
           procs[i].pid, state_name(procs[i].state),
           procs[i].sleep_count, procs[i].wakeup_count,
           to_ms(procs[i].total_sleep_cycles), to_ms(avg),
           to_ms(procs[i].max_sleep_cycles),
           to_ms(procs[i].current_sleep_cycles), procs[i].name);
  }
  print_summary();
}

static void
frequent_mode(int threshold)
{
  int n = snapshot(), i;
  if(n < 0)
    return;
  for(i = 1; i < n; i++) {
    struct proc_sleep_stat key = procs[i];
    int j = i - 1;
    while(j >= 0 &&
          (procs[j].sleep_count < key.sleep_count ||
           (procs[j].sleep_count == key.sleep_count &&
            procs[j].total_sleep_cycles < key.total_sleep_cycles))) {
      procs[j + 1] = procs[j];
      j--;
    }
    procs[j + 1] = key;
  }
  printf("PID SLEEPS/100TICKS SLEEPS NAME\n");
  for(i = 0; i < n; i++) {
    uint64 rate = summary.uptime_ticks ?
                  procs[i].sleep_count * 100 / summary.uptime_ticks : 0;
    if(threshold >= 0 && procs[i].sleep_count < (uint64)threshold)
      continue;
    printf("%d %ld %ld %s\n", procs[i].pid, rate,
           procs[i].sleep_count, procs[i].name);
  }
  print_summary();
}

static void
history_mode(int limit)
{
  int n, i;
  if(limit < 0)
    limit = SLEEP_HIST_LEN;
  if(limit > SLEEP_HIST_LEN)
    limit = SLEEP_HIST_LEN;
  n = getsleephist(history, limit);
  if(n < 0) {
    printf("sleepmon: getsleephist failed\n");
    return;
  }
  printf("SEQ TICK EVENT PID NAME CHAN(hex) DUR(ms)\n");
  for(i = 0; i < n; i++)
    printf("%ld %ld %s %d %s 0x%lx %ld\n",
           history[i].seq, history[i].timestamp_ticks,
           event_name(history[i].event_type), history[i].pid, history[i].name,
           history[i].chan, to_ms(history[i].duration_cycles));
}

static void
report_mode(int pid)
{
  int n = snapshot(), i;
  if(n < 0)
    return;
  for(i = 0; i < n; i++) {
    struct proc_sleep_stat *p = &procs[i];
    uint64 sleep_cycles, lifetime_cycles, ratio, avg;
    int pending;
    char *tag;
    if(pid >= 0 && p->pid != pid)
      continue;
    sleep_cycles = p->total_sleep_cycles + p->current_sleep_cycles;
    lifetime_cycles = summary.uptime_ticks * 1000000;
    ratio = lifetime_cycles ? sleep_cycles * 100 / lifetime_cycles : 0;
    avg = p->sleep_count ? p->total_sleep_cycles / p->sleep_count : 0;
    pending = p->sleep_count > p->wakeup_count ?
              (int)(p->sleep_count - p->wakeup_count) : 0;
    if(p->total_sleep_cycles >= 100000000)
      tag = "HEAVY_SLEEPER";
    else if(p->sleep_count >= 5 && p->max_sleep_cycles < 100000000)
      tag = "FREQUENT_IO";
    else
      tag = "CPU_ACTIVE";
    printf("PID %d NAME %s STATE %s\n", p->pid, p->name,
           state_name(p->state));
    printf("  sleeps=%ld wakeups=%ld pending_wakeups=%d\n",
           p->sleep_count, p->wakeup_count, pending);
    printf("  sleep_ratio=%ld%% average=%ld ms peak=%ld ms\n",
           ratio, to_ms(avg), to_ms(p->max_sleep_cycles));
    printf("  last_sleep_chan=0x%lx classification=%s\n",
           p->last_chan, tag);
  }
  if(pid >= 0 && find_pid(n, pid) == 0)
    printf("PID %d not found\n", pid);
}

static struct proc_sleep_stat *
find_in(struct proc_sleep_stat *a, int n, int pid)
{
  int i;
  for(i = 0; i < n; i++)
    if(a[i].pid == pid)
      return &a[i];
  return 0;
}

static void
watch_mode(int interval, int count)
{
  struct sys_sleep_summary sb, sa;
  int oldn = getsleepstat(watch_before, &sb, MAXP), i, round;
  if(oldn < 0)
    return;
  for(round = 0; round < count; round++) {
    pause(interval);
    int newn = getsleepstat(watch_after, &sa, MAXP);
    if(newn < 0)
      return;
    printf("\nInterval %d\n", round + 1);
    printf("PID DSLEEPS DWAKEUPS DSLEEP(ms) NAME\n");
    for(i = 0; i < newn; i++) {
      struct proc_sleep_stat *a = &watch_after[i];
      struct proc_sleep_stat *b = find_in(watch_before, oldn, a->pid);
      uint64 ds = b ? a->sleep_count - b->sleep_count : a->sleep_count;
      uint64 dw = b ? a->wakeup_count - b->wakeup_count : a->wakeup_count;
      uint64 dc = b ? (a->total_sleep_cycles >= b->total_sleep_cycles ?
                       a->total_sleep_cycles - b->total_sleep_cycles : 0)
                    : a->total_sleep_cycles;
      printf("%d %ld %ld %ld %s\n", a->pid, ds, dw, to_ms(dc), a->name);
    }
    for(i = 0; i < oldn; i++)
      watch_before[i] = watch_after[i];
    oldn = newn;
  }
}

int
main(int argc, char *argv[])
{
  int limit, threshold, pid, interval, count;

  if(argc == 1) {
    default_mode();
  } else if(argv[1][0] == '-' && argv[1][1] == 'f') {
    threshold = argc > 2 ? atoi(argv[2]) : -1;
    frequent_mode(threshold);
  } else if(argv[1][0] == '-' && argv[1][1] == 'h') {
    limit = argc > 2 ? atoi(argv[2]) : SLEEP_HIST_LEN;
    history_mode(limit);
  } else if(argv[1][0] == '-' && argv[1][1] == 'r') {
    pid = argc > 2 ? atoi(argv[2]) : -1;
    report_mode(pid);
  } else if(argv[1][0] == '-' && argv[1][1] == 'w') {
    if(argc < 4) {
      printf("usage: sleepmon -w ticks count\n");
      return 1;
    }
    interval = atoi(argv[2]);
    count = atoi(argv[3]);
    if(interval < 1 || count < 1) {
      printf("usage: sleepmon -w ticks count\n");
      return 1;
    }
    watch_mode(interval, count);
  } else {
    printf("usage: sleepmon [-f [threshold] | -h [limit] | -r [pid] | -w ticks count]\n");
  }
  return 0;
}
