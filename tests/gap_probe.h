/* SPDX-License-Identifier: MIT
 * Scheduling-gap probe for functional deadline tests.
 *
 * A deadline assertion on an emulated target cannot tell a late filesystem
 * reply from a guest CPU that made no progress. This probe runs one thread
 * per CPU at priority 60 and one at the default priority; each repeatedly
 * sleeps 1 ms and records its largest overrun. A priority-60 overrun means
 * that CPU itself was not executing; a default-priority overrun also includes
 * contention from equal-priority threads. The probe never changes a deadline
 * or a verdict. It only reports what the target was able to schedule.
 */
#ifndef QF_GAP_PROBE_H
#define QF_GAP_PROBE_H
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#define QF_PROBE_CPUS 8
/* Must live in memory shared with the probe process (MAP_SHARED). */
struct qf_gap_probe {
    _Atomic int measuring;
    _Atomic uint64_t frozen[QF_PROBE_CPUS], contended[QF_PROBE_CPUS];
};
static struct qf_gap_probe *qf_gap_state;
static unsigned qf_gap_cpus(void)
{
    return _syspage_ptr->num_cpu < QF_PROBE_CPUS ? _syspage_ptr->num_cpu : QF_PROBE_CPUS;
}
static void *qf_gap_thread(void *p)
{
    unsigned cpu = (unsigned)((uintptr_t)p >> 1);
    int high = (int)((uintptr_t)p & 1);
    uintptr_t mask = (uintptr_t)1 << cpu;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask) == -1)
        return NULL;
    if (high) {
        struct sched_param s = {.sched_priority = 60};
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &s))
            return NULL;
    }
    _Atomic uint64_t *slot = high ? &qf_gap_state->frozen[cpu] : &qf_gap_state->contended[cpu];
    for (;;) {
        struct timespec a, b, t = {0, 1000000};
        if (clock_gettime(CLOCK_MONOTONIC, &a))
            return NULL;
        nanosleep(&t, NULL);
        if (clock_gettime(CLOCK_MONOTONIC, &b))
            return NULL;
        uint64_t gap = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ULL + b.tv_nsec - a.tv_nsec;
        if (atomic_load(&qf_gap_state->measuring) && gap > atomic_load(slot))
            atomic_store(slot, gap);
    }
}
/* Fork the probe before the caller creates threads. The child inherits the
 * caller's atexit() handlers, so it only ever leaves through _exit(). */
static pid_t qf_gap_start(struct qf_gap_probe *shared_state)
{
    qf_gap_state = shared_state;
    pid_t child = fork();
    if (child)
        return child;
    for (uintptr_t i = 0; i < 2u * qf_gap_cpus(); i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, qf_gap_thread, (void *)i))
            _exit(11);
    }
    for (;;)
        pause();
}
static void qf_gap_measure(int on)
{
    atomic_store(&qf_gap_state->measuring, on);
}
static uint64_t qf_gap_worst(int high)
{
    uint64_t worst = 0;
    for (unsigned i = 0; i < qf_gap_cpus(); i++) {
        uint64_t g = atomic_load(high ? &qf_gap_state->frozen[i] : &qf_gap_state->contended[i]);
        if (g > worst)
            worst = g;
    }
    return worst;
}
static void qf_gap_report(FILE *out)
{
    fprintf(out,
            "INFO largest 1 ms sleep overrun on any of %u CPUs while measured: %llu ms at "
            "priority 60, %llu ms at default priority\n",
            qf_gap_cpus(), (unsigned long long)(qf_gap_worst(1) / 1000000),
            (unsigned long long)(qf_gap_worst(0) / 1000000));
}
#endif
