#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "pstat.h"
#include "sleepstat.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

static struct spinlock statlock;
static struct rstat_sample rstat_hist[STAT_HIST_LEN];
static uint rstat_head;
static uint rstat_count;
// Last value of rstat_busy_total seen by record_rstat_sample (statlock).
static uint64 rstat_last_total;
// Global, monotonically increasing count of busy time-CSR units: the sum of
// every completed dispatch interval on every CPU, including processes that
// have since exited. Updated with an atomic add from scheduler() (no lock
// needed, never decreases); read with rstat_busy_cycles().
static uint64 rstat_busy_total;

struct spinlock sleephist_lock;
struct sleep_event sleep_hist[SLEEP_HIST_LEN];
static uint hist_idx;
static uint hist_count;
static uint64 event_seq;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  initlock(&statlock, "statlock");
  initlock(&sleephist_lock, "sleephist");
  hist_idx = 0;
  hist_count = 0;
  event_seq = 0;
  rstat_head = 0;
  rstat_count = 0;
  rstat_last_total = 0;
  rstat_busy_total = 0;
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Reset sleep/wakeup state whenever a process slot is allocated or recycled.
static void
reset_proc_sleepstat(struct proc *p)
{
  p->sleep_count = 0;
  p->wakeup_count = 0;
  p->sleep_start_time = 0;
  p->sleep_start_ticks = 0;
  p->total_sleep_cycles = 0;
  p->total_sleep_ticks = 0;
  p->last_sleep_cycles = 0;
  p->max_sleep_cycles = 0;
  p->last_sleep_chan = 0;
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  reset_proc_sleepstat(p);
  p->cpu_ticks = 0;
  p->cpu_cycles = 0;
  p->last_sched_time = 0;
  p->sched_count = 0;
  p->create_ticks = ticks;
  p->last_run_ticks = ticks;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->cpu_ticks = 0;
  p->cpu_cycles = 0;
  p->last_sched_time = 0;
  p->sched_count = 0;
  p->create_ticks = 0;
  p->last_run_ticks = 0;
  reset_proc_sleepstat(p);
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        c->proc = p;
        p->sched_count++;
        p->last_sched_time = r_time();
        p->last_run_ticks = ticks;
        swtch(&c->context, &p->context);

        // Account the complete dispatch interval while p->lock is held.
        uint64 now = r_time();
        if (now > p->last_sched_time) {
          uint64 d = now - p->last_sched_time;
          p->cpu_cycles += d;
          // Global accumulator survives freeproc(); see H1 in the report.
          __sync_fetch_and_add(&rstat_busy_total, d);
        }
        p->last_run_ticks = ticks;

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Append a sleep/wakeup event. This helper owns only sleephist_lock.
void
log_sleep_event(int pid, const char *name, int event_type, uint64 chan,
                uint64 now, uint now_ticks, uint64 duration_cycles)
{
  struct sleep_event *e;

  acquire(&sleephist_lock);
  e = &sleep_hist[hist_idx];
  memset(e, 0, sizeof(*e));
  event_seq++;
  e->seq = event_seq;
  e->timestamp_ticks = now_ticks;
  e->timestamp_cycles = now;
  e->pid = pid;
  e->event_type = event_type;
  safestrcpy(e->name, name, sizeof(e->name));
  e->chan = chan;
  e->duration_cycles = duration_cycles;
  hist_idx = (hist_idx + 1) % SLEEP_HIST_LEN;
  if (hist_count < SLEEP_HIST_LEN)
    hist_count++;
  release(&sleephist_lock);
}

static void
record_proc_wakeup(struct proc *p, int event_type)
{
  uint64 now = r_time();
  uint now_ticks = ticks;
  uint64 cycles = now > p->sleep_start_time ?
                  now - p->sleep_start_time : 0;
  uint64 dticks = now_ticks >= p->sleep_start_ticks ?
                  (uint64)(now_ticks - p->sleep_start_ticks) : 0;

  p->wakeup_count++;
  p->total_sleep_cycles += cycles;
  p->total_sleep_ticks += dticks;
  p->last_sleep_cycles = cycles;
  if (cycles > p->max_sleep_cycles)
    p->max_sleep_cycles = cycles;
  log_sleep_event(p->pid, p->name, event_type, p->last_sleep_chan, now,
                  now_ticks, cycles);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();
  uint64 now;
  uint now_ticks;

  acquire(&p->lock);
  if (p->chan != 0) {
    now = r_time();
    now_ticks = ticks;
    p->sleep_count++;
    p->sleep_start_time = now;
    p->sleep_start_ticks = now_ticks;
    p->last_sleep_chan = (uint64)p->chan;
    log_sleep_event(p->pid, p->name, SLEEP_EVT_SLEEP,
                    (uint64)p->chan, now, now_ticks, 0);
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      if (p->state == SLEEPING)
        record_proc_wakeup(p, SLEEP_EVT_WAKEUP);
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        record_proc_wakeup(p, SLEEP_EVT_KILLWAKE);
        p->chan = 0;
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.

// Total busy time-CSR units ever dispatched (monotonic, includes exited
// processes). Safe to call from any context.
uint64
rstat_busy_cycles(void)
{
  return __atomic_load_n(&rstat_busy_total, __ATOMIC_RELAXED);
}

// Take a consistent snapshot of one proc slot for getrstat().
// Returns 1 and fills *e if the slot is in use, 0 if it is UNUSED.
//
// Lock order: wait_lock, then p->lock (the same order as kexit/kwait).
// wait_lock protects p->parent. While it is held, a parent slot cannot be
// reaped (freeproc runs in kwait under wait_lock, and exit() reparents
// children under wait_lock before the parent becomes a ZOMBIE), so reading
// p->parent->pid without the parent's own lock is safe -- and taking the
// parent's p->lock as well would be a second p->lock and violate xv6 rules.
// Only small, bounded work happens under the locks; the caller does the
// copyout after we return.
int
rstat_snapshot_proc(int idx, struct proc_rstat *e)
{
  struct proc *p = &proc[idx];
  int present = 0;

  acquire(&wait_lock);
  acquire(&p->lock);
  if (p->state != UNUSED) {
    uint64 used = p->cpu_cycles;
    if (p->state == RUNNING) {
      uint64 now = r_time();
      if (now > p->last_sched_time)
        used += now - p->last_sched_time;
    }
    memset(e, 0, sizeof(*e));
    e->pid = p->pid;
    e->ppid = p->parent ? p->parent->pid : 0;
    e->state = p->state;
    safestrcpy(e->name, p->name, sizeof(e->name));
    e->cpu_ticks = p->cpu_ticks;
    e->cpu_cycles = used;
    e->sched_count = p->sched_count;
    e->create_ticks = p->create_ticks;
    e->last_run_ticks = p->last_run_ticks;
    present = 1;
  }
  release(&p->lock);
  release(&wait_lock);
  return present;
}

// Snapshot sleep/wakeup data for one process slot.
// The wait_lock/p->lock pair keeps parent and process state consistent.
static int
sleepstat_snapshot_proc(int idx, struct proc_sleep_stat *e)
{
  struct proc *p = &proc[idx];
  int present = 0;

  acquire(&wait_lock);
  acquire(&p->lock);
  if (p->state != UNUSED) {
    uint64 now = r_time();
    memset(e, 0, sizeof(*e));
    e->pid = p->pid;
    e->ppid = p->parent ? p->parent->pid : 0;
    e->state = p->state;
    safestrcpy(e->name, p->name, sizeof(e->name));
    e->sleep_count = p->sleep_count;
    e->wakeup_count = p->wakeup_count;
    e->total_sleep_cycles = p->total_sleep_cycles;
    e->total_sleep_ticks = p->total_sleep_ticks;
    e->last_sleep_cycles = p->last_sleep_cycles;
    e->max_sleep_cycles = p->max_sleep_cycles;
    e->last_chan = p->last_sleep_chan;
    if (p->state == SLEEPING) {
      if (now > p->sleep_start_time)
        e->current_sleep_cycles = now - p->sleep_start_time;
      else
        e->current_sleep_cycles = 0;
    }
    present = 1;
  }
  release(&p->lock);
  release(&wait_lock);
  return present;
}

// Copy per-process sleep statistics and a system-wide summary to user memory.
// Entries are staged on a kernel page in bounded chunks; copyout runs after
// process locks have been released.
int
kgetsleepstat(uint64 procs_addr, uint64 summary_addr, int max_procs)
{
  struct proc_sleep_stat *buf;
  struct proc_sleep_stat entry;
  struct sys_sleep_summary summary;
  struct proc *me = myproc();
  int i, count = 0, active = 0, staging_count = 0, copied_count = 0;
  int entries_per_page;

  if (procs_addr == 0 || summary_addr == 0 ||
      max_procs < 0 || max_procs > SLEEP_MAX_PROCS)
    return -1;

  buf = (struct proc_sleep_stat *)kalloc();
  if (buf == 0)
    return -1;

  memset(&summary, 0, sizeof(summary));
  summary.freq_pid = -1;
  summary.longest_pid = -1;

  entries_per_page = PGSIZE / sizeof(*buf);
  for (i = 0; i < NPROC; i++) {
    if (!sleepstat_snapshot_proc(i, &entry))
      continue;
    active++;
    summary.total_sleeps += entry.sleep_count;
    summary.total_wakeups += entry.wakeup_count;
    summary.total_sleep_cycles += entry.total_sleep_cycles;
    if (entry.state == SLEEPING)
      summary.sleeping_now++;
    if (summary.freq_pid < 0 ||
        entry.sleep_count > summary.freq_sleep_count) {
      summary.freq_pid = entry.pid;
      summary.freq_sleep_count = entry.sleep_count;
      safestrcpy(summary.freq_name, entry.name, sizeof(summary.freq_name));
    }
    if (summary.longest_pid < 0 ||
    entry.max_sleep_cycles > summary.longest_sleep_cycles) {
  summary.longest_pid = entry.pid;
  summary.longest_sleep_cycles = entry.max_sleep_cycles;
  safestrcpy(summary.longest_name, entry.name, sizeof(summary.longest_name));
}
    if (count < max_procs) {
      buf[staging_count++] = entry;
      count++;
      if (staging_count == entries_per_page) {
        if (copyout(me->pagetable, me->sz,
                    procs_addr + (uint64)copied_count * sizeof(entry),
                    (char *)buf,
                    (uint64)staging_count * sizeof(entry)) < 0) {
          kfree(buf);
          return -1;
        }
        copied_count += staging_count;
        staging_count = 0;
      }
    }
  }

  if (staging_count > 0) {
    if (copyout(me->pagetable, me->sz,
                procs_addr + (uint64)copied_count * sizeof(entry),
                (char *)buf,
                (uint64)staging_count * sizeof(entry)) < 0) {
      kfree(buf);
      return -1;
    }
  }

  summary.active_count = active;
  acquire(&tickslock);
  summary.uptime_ticks = ticks;
  release(&tickslock);

  if (copyout(me->pagetable, me->sz, summary_addr,
              (char *)&summary, sizeof(summary)) < 0) {
    kfree(buf);
    return -1;
  }
  kfree(buf);
  return count;
}

// Copy chronological sleep/wakeup events into a kernel page, oldest first.
int
kgetsleephist(uint64 hist_addr, int max_events)
{
  struct sleep_event *buf;
  struct proc *me = myproc();
  int n, i, start;

  if (hist_addr == 0 || max_events < 0 || max_events > SLEEP_HIST_LEN)
    return -1;
  if (max_events == 0)
    return 0;

  buf = (struct sleep_event *)kalloc();
  if (buf == 0)
    return -1;

  acquire(&sleephist_lock);
  n = hist_count;
  if (n > max_events)
    n = max_events;
  start = (hist_idx + SLEEP_HIST_LEN - hist_count) % SLEEP_HIST_LEN;
  if (n < hist_count)
    start = (start + hist_count - n) % SLEEP_HIST_LEN;
  for (i = 0; i < n; i++)
    buf[i] = sleep_hist[(start + i) % SLEEP_HIST_LEN];
  release(&sleephist_lock);

  if (copyout(me->pagetable, me->sz, hist_addr, (char *)buf,
              (uint64)n * sizeof(buf[0])) < 0) {
    kfree(buf);
    return -1;
  }
  kfree(buf);
  return n;
}

// Record one system-wide runtime sample (called from hart 0's timer
// interrupt, interrupts off). Process locks are acquired one at a time and
// released before statlock is taken, so no lock is ever nested.
//
// delta_busy_cycles comes from the monotonic global accumulator, NOT from the
// sum of live processes' cpu_cycles: that sum drops whenever a process is
// reaped, which made the old delta wrong or clamped to zero (finding H1).
void
record_rstat_sample(uint64 current_ticks)
{
  struct rstat_sample sample;
  uint64 top = 0;
  int top_pid = -1;
  uint64 runnable = 0;
  struct proc *p;

  memset(&sample, 0, sizeof(sample));
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED) {
      uint64 used = p->cpu_cycles;
      if (p->state == RUNNING) {
        uint64 now = r_time();
        if (now > p->last_sched_time)
          used += now - p->last_sched_time;
      }
      if (p->state == RUNNABLE)
        runnable++;
      if (used > top) {
        top = used;
        top_pid = p->pid;
      }
    }
    release(&p->lock);
  }

  acquire(&statlock);
  uint64 busy = rstat_busy_cycles();
  sample.timestamp_ticks = current_ticks;
  sample.delta_busy_cycles = busy >= rstat_last_total ?
                             busy - rstat_last_total : 0; // never negative
  sample.runnable_count = runnable;
  sample.top_pid = top_pid;
  sample.top_cycles = top;
  rstat_last_total = busy;
  rstat_hist[rstat_head] = sample;
  rstat_head = (rstat_head + 1) % STAT_HIST_LEN;
  if (rstat_count < STAT_HIST_LEN)
    rstat_count++;
  release(&statlock);
}

// Copy a chronological (oldest first) snapshot of the history ring into
// kernel memory. If fewer than rstat_count samples are requested, the NEWEST
// max_samples samples are returned, still in chronological order.
// out must have room for max_samples entries.
int
get_rstat_history(struct rstat_sample *out, int max_samples)
{
  int n, i, start;

  if (out == 0 || max_samples < 0)
    return -1;
  acquire(&statlock);
  n = rstat_count;
  if (n > max_samples)
    n = max_samples;
  start = (rstat_head + STAT_HIST_LEN - rstat_count) % STAT_HIST_LEN;
  if (n < rstat_count)
    start = (start + rstat_count - n) % STAT_HIST_LEN;
  for (i = 0; i < n; i++)
    out[i] = rstat_hist[(start + i) % STAT_HIST_LEN];
  release(&statlock);
  return n;
}

void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
