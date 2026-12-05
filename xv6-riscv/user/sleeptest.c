#include "kernel/types.h"
#include "kernel/sleepstat.h"
#include "user/user.h"

#define MAXP SLEEP_MAX_PROCS
#define TICK_UNITS 10000

static struct proc_sleep_stat procs[MAXP];
static struct sys_sleep_summary summary;
static struct sleep_event history[SLEEP_HIST_LEN];

static int
fail(char *s)
{
  printf("FAIL: %s\n", s);
  return -1;
}

static int
snap(void)
{
  return getsleepstat(procs, &summary, MAXP);
}

static struct proc_sleep_stat *
lookup(int n, int pid)
{
  int i;
  for(i = 0; i < n; i++)
    if(procs[i].pid == pid)
      return &procs[i];
  return 0;
}

static void
reap_all(void)
{
  int pid, status;
  while((pid = wait(&status)) > 0)
    ;
}

static int
test_pause(void)
{
  int pid = fork();
  if(pid < 0)
    return fail("fork in pause test");
  if(pid == 0) {
    pause(20);
    exit(0);
  }
  pause(22);
  int n = snap();
  struct proc_sleep_stat *p = n > 0 ? lookup(n, pid) : 0;
  if(p == 0)
    return fail("pause child not found");
  if(p->sleep_count < 1)
    return fail("pause child sleep_count < 1");
  if(p->wakeup_count < 1 && p->state == 2)
    return fail("pause child unexpectedly not woken");
  if(p->total_sleep_cycles + p->current_sleep_cycles <
     150 * TICK_UNITS)
    return fail("pause child sleep duration too short");
  reap_all();
  printf("PASS: sleep/wakeup count and duration\n");
  return 0;
}

static int
test_frequency(void)
{
  int pa = fork();
  if(pa < 0)
    return fail("fork A");
  if(pa == 0) {
    int i;
    for(i = 0; i < 15; i++)
      pause(1);
    exit(0);
  }
  int pb = fork();
  if(pb < 0)
    return fail("fork B");
  if(pb == 0) {
    pause(10);
    exit(0);
  }
  pause(12);
  int n = snap();
  struct proc_sleep_stat *a = n > 0 ? lookup(n, pa) : 0;
  struct proc_sleep_stat *b = n > 0 ? lookup(n, pb) : 0;
  if(a == 0 || b == 0)
    return fail("frequency test children missing");
  if(a->sleep_count <= b->sleep_count)
    return fail("child A not more frequent than child B");
  if(summary.freq_sleep_count < a->sleep_count)
    return fail("frequent sleeper summary incorrect");
  reap_all();
  printf("PASS: frequent sleeper identification\n");
  return 0;
}

static int
test_pipe_live(void)
{
  int p[2];
  if(pipe(p) < 0)
    return fail("pipe");
  int pid = fork();
  if(pid < 0)
    return fail("fork pipe child");
  if(pid == 0) {
    char c;
    close(p[1]);
    read(p[0], &c, 1);
    close(p[0]);
    exit(0);
  }
  close(p[0]);
  pause(3);
  int n = snap();
  struct proc_sleep_stat *child = n > 0 ? lookup(n, pid) : 0;
  if(child == 0) {
    close(p[1]);
    reap_all();
    return fail("pipe child not found");
  }
  if(child->state != 2)
    return fail("pipe child not sleeping");
  if(child->current_sleep_cycles == 0)
    return fail("pipe child live duration is zero");
  if(child->last_chan == 0)
    return fail("pipe child channel is zero");
  uint64 before = child->wakeup_count;
  write(p[1], "x", 1);
  close(p[1]);
  pause(2);
  n = snap();
  child = n > 0 ? lookup(n, pid) : 0;
  if(child == 0 || child->wakeup_count < before + 1)
    return fail("pipe wakeup count did not increase");
  reap_all();
  printf("PASS: live sleep state and channel tracking\n");
  return 0;
}

static int
test_history(void)
{
  int pid = fork();
  if(pid < 0)
    return fail("fork history child");
  if(pid == 0) {
    pause(2);
    exit(0);
  }
  pause(4);
  int n = getsleephist(history, SLEEP_HIST_LEN);
  int i, found_sleep = 0, found_wakeup = 0;
  uint64 prev = 0;
  if(n < 0)
    return fail("getsleephist failed");
  for(i = 0; i < n; i++) {
    if(i && history[i].seq <= prev)
      return fail("history sequence is not increasing");
    prev = history[i].seq;
    if(history[i].pid == pid && history[i].event_type == SLEEP_EVT_SLEEP)
      found_sleep = 1;
    if(history[i].pid == pid && history[i].event_type == SLEEP_EVT_WAKEUP) {
      found_wakeup = 1;
      if(history[i].duration_cycles == 0)
        return fail("wakeup duration is zero");
    }
  }
  if(!found_sleep)
    return fail("child sleep event missing");
  if(!found_wakeup)
    return fail("child wakeup event missing");
  reap_all();
  printf("PASS: event history chronology\n");
  return 0;
}

static int
test_safety(void)
{
  if(getsleepstat((struct proc_sleep_stat *)-1,
                  &summary, 1) != -1)
    return fail("invalid sleepstat pointer accepted");
  if(getsleephist((struct sleep_event *)-1, 1) != -1)
    return fail("invalid sleephist pointer accepted");
  int i, pids[4];
  for(i = 0; i < 4; i++) {
    pids[i] = fork();
    if(pids[i] == 0) {
      pause(2);
      exit(0);
    }
  }
  for(i = 0; i < 10; i++) {
    snap();
    pause(1);
  }
  reap_all();
  printf("PASS: invalid-pointer safety and concurrent stress\n");
  return 0;
}

int
main(void)
{
  int rc = 0;
  rc |= test_pause();
  rc |= test_frequency();
  rc |= test_pipe_live();
  rc |= test_history();
  rc |= test_safety();
  if(rc == 0)
    printf("ALL SLEEPTESTS PASSED\n");
  return rc;
}
