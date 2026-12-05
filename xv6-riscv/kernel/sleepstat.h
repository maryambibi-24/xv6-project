#ifndef _SLEEPSTAT_H_
#define _SLEEPSTAT_H_

#include "kernel/types.h"
#include "param.h"

#define SLEEP_MAX_PROCS 64
#define SLEEP_HIST_LEN 64

#define SLEEP_EVT_SLEEP 1
#define SLEEP_EVT_WAKEUP 2
#define SLEEP_EVT_KILLWAKE 3

struct proc_sleep_stat {
  int pid;
  int ppid;
  int state;
  char name[16];
  uint64 sleep_count;
  uint64 wakeup_count;
  uint64 total_sleep_cycles;
  uint64 total_sleep_ticks;
  uint64 last_sleep_cycles;
  uint64 max_sleep_cycles;
  uint64 current_sleep_cycles;
  uint64 last_chan;
};

struct sys_sleep_summary {
  uint64 uptime_ticks;
  int active_count;
  int sleeping_now;
  uint64 total_sleeps;
  uint64 total_wakeups;
  uint64 total_sleep_cycles;
  int freq_pid;
  uint64 freq_sleep_count;
  char freq_name[16];
  int longest_pid;
  uint64 longest_sleep_cycles;
  char longest_name[16];
};

struct sleep_event {
  uint64 seq;
  uint64 timestamp_ticks;
  uint64 timestamp_cycles;
  int pid;
  int event_type;
  char name[16];
  uint64 chan;
  uint64 duration_cycles;
};

#endif
