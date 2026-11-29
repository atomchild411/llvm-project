//===-- irix/clock.c - CLOCK_MONOTONIC for IRIX ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// clock_gettime and clock_getres with CLOCK_MONOTONIC, which IRIX lacks;
// clang's IRIX <time.h> routes calls here (as __irix_clock_gettime and
// __irix_clock_getres) and defines CLOCK_MONOTONIC to an id IRIX does not
// use. Every other clock goes to IRIX's own functions.
//
// The monotonic time is the machine's cycle counter where it is 64 bits
// wide (Challenge, Onyx, Origin, Octane, Fuel, Tezro): IRIX gives its
// physical address and period (syssgi SGI_QUERY_CYCLECNTR), any program may
// map it from /dev/mmem, and reading it is a load -- no system call, and
// steps of the counter's period (80 ns on an Octane). It never goes back
// and does not wrap for centuries.
//
// Where the counter is 32 bits (Indy, Indigo2, O2), or cannot be mapped,
// the monotonic time is times(), the clock ticks since boot: it never goes
// back when the date is set, and its 32 bits of ticks (100 a second) last
// 497 days. Its steps are 10 ms, and each reading is a system call. A 32-bit
// counter wraps -- every 43 seconds on an Indigo2 R10000 -- so it cannot
// serve alone.
//
// CLOCK_PROCESS_CPUTIME_ID, which IRIX also lacks, is the user and system
// time times() reports for the process, in the same steps; and so is
// CLOCK_THREAD_CPUTIME_ID, since IRIX has no per-thread CPU clock (exact for
// a single-threaded program, more than the thread's time otherwise).
//
// Its own file, so a program is only given these when it asks for them.
//
//===----------------------------------------------------------------------===//

#if defined(__sgi)

#include <errno.h>
#include "irix_errno.h"
#include <fcntl.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/syssgi.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

// IRIX's own, under their own names (the <time.h> wrapper renames the
// declarations a program sees).
extern int __irix_libc_clock_gettime(clockid_t, struct timespec *)
    __asm__("clock_gettime");
extern int __irix_libc_clock_getres(clockid_t, struct timespec *)
    __asm__("clock_getres");

#if !defined(__IRIX_CLOCK_MONOTONIC) ||                                       \
    !defined(__IRIX_CLOCK_PROCESS_CPUTIME_ID) ||                              \
    !defined(__IRIX_CLOCK_THREAD_CPUTIME_ID)
#error "clang's IRIX <time.h> wrapper defines the __IRIX_CLOCK_ ids"
#endif

static int cpu_clock(clockid_t id) {
  return id == __IRIX_CLOCK_PROCESS_CPUTIME_ID ||
         id == __IRIX_CLOCK_THREAD_CPUTIME_ID;
}

static long ticks_per_second(void) {
  static long hz;
  if (!hz) {
    hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0)
      hz = 100;
  }
  return hz;
}

// The 64-bit cycle counter, once mapped: its address, or NO_COUNTER when
// there is none to use, or null before the first look. Its period, in
// picoseconds, is set before the address is published.
#define NO_COUNTER ((volatile unsigned long long *)-1)
static volatile unsigned long long *counter;
static unsigned int counter_ps;

static volatile unsigned long long *map_counter(void) {
  unsigned int ps = 0;
  ptrdiff_t phys;
  long page;
  int fd;
  void *at;
  if (syssgi(SGI_CYCLECNTR_SIZE) != 64)
    return NO_COUNTER;
  phys = syssgi(SGI_QUERY_CYCLECNTR, &ps);
  page = sysconf(_SC_PAGESIZE);
  if (phys == -1 || ps == 0 || page <= 0)
    return NO_COUNTER;
  fd = open("/dev/mmem", O_RDONLY);
  if (fd < 0)
    return NO_COUNTER;
  at = mmap(0, (size_t)page, PROT_READ, MAP_PRIVATE, fd,
            (off_t)(phys & ~(ptrdiff_t)(page - 1)));
  close(fd);
  if (at == MAP_FAILED)
    return NO_COUNTER;
  counter_ps = ps;
  return (volatile unsigned long long *)((char *)at +
                                         (phys & (ptrdiff_t)(page - 1)));
}

// The counter, mapping it on first use. Threads that race to map it each
// map a page; the first to publish wins and the others unmap theirs. The
// look leaves errno as it was: a clock_gettime that succeeds sets none.
static volatile unsigned long long *the_counter(void) {
  volatile unsigned long long *c = __atomic_load_n(&counter, __ATOMIC_ACQUIRE);
  volatile unsigned long long *mine, *none = 0;
  int global_errno, thread_errno;
  if (c)
    return c;
  global_errno = __irix_global_errno;
  thread_errno = *__oserror();
  mine = map_counter();
  __irix_global_errno = global_errno;
  *__oserror() = thread_errno;
  if (__atomic_compare_exchange_n(&counter, &none, mine, 0, __ATOMIC_RELEASE,
                                  __ATOMIC_ACQUIRE))
    return mine;
  if (mine != NO_COUNTER) {
    long page = sysconf(_SC_PAGESIZE);
    munmap((void *)((ptrdiff_t)mine & ~(ptrdiff_t)(page - 1)), (size_t)page);
  }
  return none;
}

// Counter ticks to a timespec. Ticks times picoseconds would overflow 64
// bits after hours, so whole millions of ticks (each million is ps * 1000
// nanoseconds) are taken apart from the rest.
static void ticks_to_timespec(unsigned long long ticks, unsigned int ps,
                              struct timespec *ts) {
  unsigned long long ns = (ticks / 1000000ULL) * ps * 1000ULL +
                          (ticks % 1000000ULL) * ps / 1000ULL;
  ts->tv_sec = (time_t)(ns / 1000000000ULL);
  ts->tv_nsec = (long)(ns % 1000000000ULL);
}

int __irix_clock_gettime(clockid_t id, struct timespec *ts) {
  if (id == __IRIX_CLOCK_MONOTONIC) {
    volatile unsigned long long *c = the_counter();
    if (c != NO_COUNTER) {
      if (!ts) {
        __irix_seterrno(EFAULT);
        return -1;
      }
      ticks_to_timespec(*c, counter_ps, ts);
      return 0;
    }
  }
  if (id == __IRIX_CLOCK_MONOTONIC || cpu_clock(id)) {
    struct tms t;
    unsigned long ticks = (unsigned long)times(&t);
    long hz = ticks_per_second();
    if (!ts) {
      __irix_seterrno(EFAULT);
      return -1;
    }
    if (cpu_clock(id))
      ticks = (unsigned long)t.tms_utime + (unsigned long)t.tms_stime;
    ts->tv_sec = (time_t)(ticks / (unsigned long)hz);
    ts->tv_nsec = (long)(ticks % (unsigned long)hz) * (1000000000L / hz);
    return 0;
  }
  return __irix_libc_clock_gettime(id, ts);
}

int __irix_clock_getres(clockid_t id, struct timespec *ts) {
  if (id == __IRIX_CLOCK_MONOTONIC && the_counter() != NO_COUNTER) {
    if (ts) {
      ts->tv_sec = 0;
      ts->tv_nsec = (long)((counter_ps + 999U) / 1000U);
    }
    return 0;
  }
  if (id == __IRIX_CLOCK_MONOTONIC || cpu_clock(id)) {
    if (ts) {
      ts->tv_sec = 0;
      ts->tv_nsec = 1000000000L / ticks_per_second();
    }
    return 0;
  }
  return __irix_libc_clock_getres(id, ts);
}

#endif // defined(__sgi)
