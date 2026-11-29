# xv6-RISC-V: Process Runtime Statistics

## Student Information

-   **Student Name:** Maryam Bibi
-   **Roll No.:** BCS-F24-M16
-   **Project:** xv6-RISC-V Kernel Enhancement
-   **Implemented Module:** Process Runtime Statistics

## Project Overview

This project extends the educational xv6-RISC-V operating system with a
**Process Runtime Statistics** feature. It collects information about
processes and shows how much CPU time they have used.

The feature is designed to help understand process scheduling and CPU
usage in an operating system.

## Main Features

-   Tracks the CPU runtime of each process.
-   Counts how many times a process is selected by the scheduler
    (dispatch count).
-   Tracks timer ticks for running processes.
-   Displays process details such as PID, parent PID, and process state.
-   Provides a summary of recorded CPU runtime.
-   Compares the runtime of two processes.
-   Stores and displays recent runtime history using a fixed-size
    circular buffer.
-   Preserves cumulative recorded CPU time when processes exit.

**Runtime note:** CPU runtime is measured using the RISC-V time counter
across process scheduling intervals. It includes time spent in user mode
and kernel mode while the process is running; it is not an instruction
count.

## User Commands

The project includes two user programs:

### `pstat`

Run these commands at the xv6 shell prompt (`$`):

  -----------------------------------------------------------------------
  Command                             Description
  ----------------------------------- -----------------------------------
  `pstat`                             Displays process runtime
                                      statistics.

  `pstat -s`                          Displays an overall statistics
                                      summary.

  `pstat -h`                          Displays recent runtime history.

  `pstat -c 1 2`                      Compares the runtime of processes
                                      with PID 1 and PID 2.

  `pstat -w 10 3`                     Displays runtime updates at
                                      intervals.
  -----------------------------------------------------------------------

In the watch command, `10` is the update interval and `3` is the number
of updates.

### `rstattest`

-   `rstattest` runs the custom runtime statistics tests.
-   `rstattest wrap` tests the history circular-buffer wraparound.

## Important Project Files

  -----------------------------------------------------------------------
  File                                Purpose
  ----------------------------------- -----------------------------------
  `kernel/proc.c`                     Tracks process runtime and
                                      scheduler dispatches.

  `kernel/pstat.h`                    Defines the runtime statistics data
                                      structures.

  `kernel/sysproc.c`                  Implements the statistics system
                                      calls.

  `kernel/defs.h`                     Contains kernel function
                                      declarations.

  `kernel/syscall.h` and              Define and connect the new system
  `kernel/syscall.c`                  calls.

  `kernel/trap.c`                     Tracks timer ticks for running
                                      processes.

  `user/pstat.c`                      Displays statistics and reports.

  `user/rstattest.c`                  Contains custom tests for the
                                      feature.

  `Makefile`                          Adds the new user programs to the
                                      xv6 build.

  `RUNTIME_STATS.md`                  Provides additional implementation
                                      and usage notes.
  -----------------------------------------------------------------------

## Build and Run

You need a RISC-V GNU toolchain and QEMU configured for RISC-V, along
with the usual xv6 build tools.

From the project directory, run these commands in the Ubuntu terminal:

``` bash
make clean
make
make qemu CPUS=3
```

When the xv6 shell prompt (`$`) appears, run a command such as:

``` text
pstat
```

To exit QEMU, press `Ctrl+A`, release the keys, and then press `X`.

## Testing

The implementation was tested with the custom runtime statistics tests,
the history wraparound test, and the xv6 user tests.

  -----------------------------------------------------------------------
  Test                                Reported result
  ----------------------------------- -----------------------------------
  `rstattest` (9 custom checks)       All tests passed on CPUS=1 and
                                      CPUS=3.

  `rstattest wrap`                    Passed on CPUS=1 and CPUS=3.

  `usertests -q`                      All tests passed on CPUS=3.
  -----------------------------------------------------------------------

Run these tests from the xv6 shell (`$`):

``` text
rstattest
rstattest wrap
usertests -q
```

## Notes

-   `TOP_PID` and `TOP_CPU` in the history output refer to the process
    with the highest cumulative recorded runtime, not necessarily the
    process with the highest runtime during that single history
    interval.
-   Runtime values depend on the time-counter resolution and represent
    measured scheduling intervals.
-   This repository is based on the xv6-RISC-V teaching operating
    system. xv6 is inspired by Unix Version 6 and is maintained as an
    educational operating system by its contributors.

## Acknowledgment

xv6 is an educational operating system inspired by Unix Version 6. The
xv6 project and its contributors are acknowledged for providing the
original operating-system codebase used for this enhancement.
