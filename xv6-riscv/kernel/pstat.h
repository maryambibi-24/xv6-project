#ifndef _PSTAT_H_
#define _PSTAT_H_

#include "param.h"

#define STAT_HIST_LEN 64
#define STAT_SAMPLE_INTERVAL 10
#define RSTAT_MAX_PROCS NPROC

/* Values of state match enum procstate in kernel/proc.h. */
struct proc_rstat {
  int pid;
  int ppid;
  int state;
  char name[16];
  uint64 cpu_ticks;
  uint64 cpu_cycles;
  uint64 sched_count;
  uint64 create_ticks;
  uint64 last_run_ticks;
};

/*
 * System-wide summary returned by getrstat().
 *
 * active_count, total_proc_cycles, total_sched_count, max_* and min_* are
 * computed over ALL non-UNUSED process slots, even when the caller's buffer
 * was too small to receive every entry (see returned_count / truncated).
 *
 * total_proc_cycles is the sum over LIVE processes only; it DECREASES when a
 * process is reaped. total_busy_cycles is a global, monotonically increasing
 * accumulator of every completed dispatch interval on every CPU, including
 * processes that have since exited. Use it (not total_proc_cycles) for
 * "how much CPU work has the system done" questions.
 */
struct sys_rstat_summary {
  uint64 uptime_ticks;
  uint64 total_time_cycles;  // r_time() at snapshot: wall-clock of ONE CPU
  uint64 active_count;       // all non-UNUSED processes (not truncated)
  uint64 returned_count;     // entries actually copied to the caller
  uint64 truncated;          // 1 if returned_count < active_count
  uint64 total_proc_cycles;  // sum over live processes (can decrease)
  uint64 total_busy_cycles;  // monotonic, includes exited processes
  uint64 total_sched_count;
  int max_pid;
  uint64 max_cycles;
  char max_name[16];
  int min_pid;
  uint64 min_cycles;
  char min_name[16];
};

/*
 * One history sample, taken every STAT_SAMPLE_INTERVAL ticks by hart 0.
 * delta_busy_cycles = growth of the global busy-cycle accumulator since the
 * previous sample (completed dispatch intervals summed over all CPUs, so it
 * may legitimately reach ncpu * interval). A dispatch still in flight at the
 * sampling instant is counted in the NEXT sample.
 */
struct rstat_sample {
  uint64 timestamp_ticks;
  uint64 delta_busy_cycles;
  uint64 runnable_count;
  int top_pid;
  uint64 top_cycles;
};

#endif
