#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"
#include "pstat.h"
#include "sleepstat.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}


// One history snapshot must fit in a single kalloc() page. A kernel stack is
// only one page, so the snapshot buffer must NOT live on the stack (H2).
_Static_assert(sizeof(struct rstat_sample) * STAT_HIST_LEN <= PGSIZE,
               "history snapshot does not fit in one page");

// Return per-process runtime statistics and a system-wide summary.
//
// Returns the number of entries copied to procs (<= max_procs), or -1 on a
// bad argument or copyout failure. If more processes are active than
// max_procs, only the first max_procs (by proc-table slot) are copied, but
// the summary still describes ALL active processes and carries
// returned_count and truncated = 1 so the caller can detect this.
//
// The snapshot is taken slot by slot; it is not atomic across processes.
// Stack use is small and constant (one proc_rstat plus the summary).
uint64
sys_getrstat(void)
{
  uint64 procs_addr, summary_addr;
  int max_procs;
  int count = 0;
  int i;
  struct proc *me = myproc();
  struct sys_rstat_summary summary;
  struct proc_rstat entry;

  argaddr(0, &procs_addr);
  argaddr(1, &summary_addr);
  argint(2, &max_procs);
  if (max_procs <= 0 || max_procs > NPROC ||
      procs_addr == 0 || summary_addr == 0)
    return -1;

  memset(&summary, 0, sizeof(summary));
  summary.max_pid = -1;
  summary.min_pid = -1;

  for (i = 0; i < NPROC; i++) {
    // takes wait_lock then p->lock internally (correct xv6 lock order)
    if (!rstat_snapshot_proc(i, &entry))
      continue;

    summary.active_count++;
    summary.total_proc_cycles += entry.cpu_cycles;
    summary.total_sched_count += entry.sched_count;
    if (summary.max_pid < 0 || entry.cpu_cycles > summary.max_cycles) {
      summary.max_pid = entry.pid;
      summary.max_cycles = entry.cpu_cycles;
      safestrcpy(summary.max_name, entry.name, sizeof(summary.max_name));
    }
    if (summary.min_pid < 0 || entry.cpu_cycles < summary.min_cycles) {
      summary.min_pid = entry.pid;
      summary.min_cycles = entry.cpu_cycles;
      safestrcpy(summary.min_name, entry.name, sizeof(summary.min_name));
    }

    if (count < max_procs) {
      // no spinlock is held here, so copyout may fault/allocate safely
      if (copyout(me->pagetable, me->sz,
                  procs_addr + (uint64)count * sizeof(entry),
                  (char *)&entry, sizeof(entry)) < 0)
        return -1;
      count++;
    }
  }

  summary.returned_count = count;
  summary.truncated = summary.active_count > (uint64)count;
  summary.total_busy_cycles = rstat_busy_cycles();
  acquire(&tickslock);
  summary.uptime_ticks = ticks;
  release(&tickslock);
  summary.total_time_cycles = r_time();

  if (copyout(me->pagetable, me->sz, summary_addr, (char *)&summary,
              sizeof(summary)) < 0)
    return -1;
  return count;
}

// Return up to max_samples history records in chronological order (oldest
// first). If more samples exist than max_samples, the newest max_samples are
// returned. The snapshot is built in a kalloc()'d page, not on the (4 KB)
// kernel stack, so concurrent callers need no extra lock beyond statlock,
// which get_rstat_history() holds only for the in-kernel copy. copyout runs
// with no spinlock held.
uint64
sys_getrhist(void)
{
  uint64 samples_addr;
  int max_samples;
  int count;
  struct proc *me = myproc();
  struct rstat_sample *buf;

  argaddr(0, &samples_addr);
  argint(1, &max_samples);
  if (samples_addr == 0 || max_samples < 0 ||
      max_samples > STAT_HIST_LEN)
    return -1;
  if (max_samples == 0)
    return 0;

  buf = (struct rstat_sample *)kalloc();
  if (buf == 0)
    return -1;

  count = get_rstat_history(buf, max_samples);
  if (count < 0 ||
      copyout(me->pagetable, me->sz, samples_addr, (char *)buf,
              (uint64)count * sizeof(buf[0])) < 0) {
    kfree(buf);
    return -1;
  }
  kfree(buf);
  return count;
}

uint64
sys_getsleepstat(void)
{
  uint64 procs_addr, summary_addr;
  int max_procs;

  argaddr(0, &procs_addr);
  argaddr(1, &summary_addr);
  argint(2, &max_procs);
  return kgetsleepstat(procs_addr, summary_addr, max_procs);
}

uint64
sys_getsleephist(void)
{
  uint64 hist_addr;
  int max_events;

  argaddr(0, &hist_addr);
  argint(1, &max_events);
  return kgetsleephist(hist_addr, max_events);
}
