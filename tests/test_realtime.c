/* SPDX-License-Identifier: MIT
 * Priority isolation on one CPU. A 1 kHz loop at priority 60 shares a single
 * CPU with a QFuse filesystem and its priority-10 clients. Its wake-up lateness
 * is recorded while the filesystem is absent, busy, stalled inside a callback,
 * and killed. QFuse serves each request at its client's priority, so the loop
 * must not be delayed by filesystem work in any of those states. An identical
 * loop at priority 10 runs beside it and is reported as a contrast: it has to
 * compete with the filesystem work.
 *
 * This is a functional check on an emulated target. The verdict uses medians,
 * which show whether the phases differ. The 99th-percentile and maximum
 * figures are printed but not judged: on an emulator they follow the host's
 * scheduling of the virtual CPU. None of this is a hardware latency measurement.
 */
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "inflight_protocol.h"
#define MOUNT "/qfuse-realtime"
#define PHASES 4
#define SAMPLES 4000
#define CLIENTS 6
#define FILES 16
#define PHASE_MS 3000
static const char *names[PHASES] = {"no filesystem activity", "filesystem busy (6 clients)",
                                    "one callback stalled, others busy", "filesystem killed"};
struct shared {
    _Atomic int stop;
    _Atomic unsigned long operations;
};
static struct shared *shared;
/* [0] is the priority-60 loop, [1] the priority-10 contrast loop. */
static int64_t samples[2][PHASES][SAMPLES];
static _Atomic int counts[2][PHASES];
static _Atomic int phase = -1, loop_stop;
static pid_t server, holder, clients[CLIENTS];
static int notices[2], releases[2];
static char root[] = "/data/qfuse-realtime.XXXXXX";
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL realtime line %d: %s errno=%d\n", __LINE__, #x, errno);          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static int64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static void end(pid_t *p)
{
    if (*p > 0) {
        kill(*p, SIGKILL);
        waitpid(*p, NULL, 0);
        *p = 0;
    }
}
static void cleanup(void)
{
    for (int i = 0; i < CLIENTS; i++)
        end(&clients[i]);
    end(&holder);
    end(&server);
    char path[512];
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "%s/f%02d", root, i);
        unlink(path);
    }
    snprintf(path, sizeof(path), "%s/held", root);
    unlink(path);
    rmdir(root);
}
static void timeout_test(int n)
{
    (void)n;
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i] > 0)
            kill(clients[i], SIGKILL);
    if (holder > 0)
        kill(holder, SIGKILL);
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
/* Run this thread, and everything it creates, on one CPU only. */
static int one_cpu(unsigned cpu)
{
    unsigned size = RMSK_SIZE(_syspage_ptr->num_cpu);
    size_t bytes = sizeof(int) + 2u * size * sizeof(unsigned);
    int *request = alloca(bytes);
    memset(request, 0, bytes);
    request[0] = (int)size;
    unsigned *run = (unsigned *)(request + 1), *inherit = run + size;
    RMSK_SET(cpu, run);
    RMSK_SET(cpu, inherit);
    return ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, request);
}
static void *control_loop(void *which)
{
    int peer = which != NULL;
    struct sched_param param = {.sched_priority = peer ? 10 : 60};
    if (pthread_setschedparam(pthread_self(), peer ? SCHED_RR : SCHED_FIFO, &param))
        return (void *)1;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!atomic_load(&loop_stop)) {
        next.tv_nsec += 1000000;
        if (next.tv_nsec >= 1000000000) {
            next.tv_sec++;
            next.tv_nsec -= 1000000000;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        int64_t late = now() - ((int64_t)next.tv_sec * 1000000000LL + next.tv_nsec);
        int p = atomic_load(&phase);
        if (p >= 0) {
            int n = atomic_load(&counts[peer][p]);
            if (n < SAMPLES) {
                samples[peer][p][n] = late;
                atomic_store(&counts[peer][p], n + 1);
            }
        }
    }
    return NULL;
}
static void client(int id)
{
    char path[768], bytes[4096];
    for (unsigned i = (unsigned)id; !atomic_load(&shared->stop); i++) {
        snprintf(path, sizeof(path), MOUNT "%s/f%02u", root, i % FILES);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            (void)read(fd, bytes, sizeof(bytes));
            close(fd);
            atomic_fetch_add(&shared->operations, 1);
        } else
            nap(1); /* A client that gets an error retries, but does not spin. */
    }
    _exit(0);
}
static int compare(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}
static void measure(int p)
{
    atomic_store(&phase, p);
    nap(PHASE_MS);
    atomic_store(&phase, -1);
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(90);
    CHECK(one_cpu(0) != -1);
    struct sched_param mine = {.sched_priority = 20};
    CHECK(!sched_setscheduler(0, SCHED_RR, &mine));
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(mkdtemp(root) && !chmod(root, 0755));
    char path[768], block[8192];
    memset(block, 'Q', sizeof(block));
    for (int i = 0; i <= FILES; i++) {
        if (i < FILES)
            snprintf(path, sizeof(path), "%s/f%02d", root, i);
        else
            snprintf(path, sizeof(path), "%s/held", root);
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        CHECK(fd >= 0 && write(fd, block, sizeof(block)) == sizeof(block) && !close(fd));
    }
    pthread_t loop, contrast;
    CHECK(!pthread_create(&loop, NULL, control_loop, NULL));
    CHECK(!pthread_create(&contrast, NULL, control_loop, &contrast));
    nap(200);
    measure(0);

    CHECK(!pipe(notices) && !pipe(releases));
    CHECK(fcntl(notices[0], F_SETFL, O_NONBLOCK) != -1);
    char held[512];
    snprintf(held, sizeof(held), "%s/held", root);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        struct sched_param normal = {.sched_priority = 10};
        sched_setscheduler(0, SCHED_RR, &normal);
        char a[32], b[32];
        snprintf(a, sizeof(a), "%d", notices[1]);
        snprintf(b, sizeof(b), "%d", releases[0]);
        setenv("QFUSE_INFLIGHT_NOTIFY_FD", a, 1);
        setenv("QFUSE_INFLIGHT_RELEASE_FD", b, 1);
        setenv("QFUSE_INFLIGHT_PATH", held, 1);
        const char *binary = getenv("QFUSE_INFLIGHT_BINARY");
        execl(binary ? binary : "/data/qfuse/qfuse-inflight", "inflight", "-f", "-o", "ro", MOUNT,
              NULL);
        _exit(127);
    }
    snprintf(path, sizeof(path), MOUNT "%s", root);
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(path, &st))
            break;
        CHECK(i < 199);
        nap(100);
    }
    for (int i = 0; i < CLIENTS; i++) {
        clients[i] = fork();
        CHECK(clients[i] >= 0);
        if (!clients[i]) {
            struct sched_param normal = {.sched_priority = 10};
            sched_setscheduler(0, SCHED_RR, &normal);
            client(i);
        }
    }
    nap(300);
    unsigned long before = atomic_load(&shared->operations);
    measure(1);
    unsigned long busy = atomic_load(&shared->operations) - before;

    holder = fork();
    CHECK(holder >= 0);
    if (!holder) {
        struct sched_param normal = {.sched_priority = 10};
        sched_setscheduler(0, SCHED_RR, &normal);
        snprintf(path, sizeof(path), MOUNT "%s", held);
        int fd = open(path, O_RDONLY);
        if (fd >= 0)
            (void)pread(fd, block, 4096, QF_INFLIGHT_CHUNK);
        _exit(0);
    }
    struct qf_inflight_event event;
    int entered = 0;
    for (int i = 0; i < 5000 && !entered; i++) {
        entered = read(notices[0], &event, sizeof(event)) == (ssize_t)sizeof(event);
        if (!entered)
            nap(2);
    }
    CHECK(entered && event.caller == holder);
    before = atomic_load(&shared->operations);
    measure(2);
    unsigned long stalled = atomic_load(&shared->operations) - before;

    CHECK(!kill(server, SIGKILL));
    waitpid(server, NULL, 0);
    server = 0;
    measure(3);

    atomic_store(&shared->stop, 1);
    atomic_store(&loop_stop, 1);
    pthread_join(loop, NULL);
    pthread_join(contrast, NULL);
    for (int i = 0; i < CLIENTS; i++)
        end(&clients[i]);
    end(&holder);

    int64_t median[2][PHASES];
    printf("INFO two 1 kHz loops on CPU 0, sharing it with the filesystem and its priority-10 "
           "clients; lateness in microseconds\n");
    printf("INFO %-34s %9s %9s %9s | %9s\n", "", "prio 60", "prio 60", "prio 60", "prio 10");
    printf("INFO %-34s %9s %9s %9s | %9s\n", "phase", "median", "99th", "max", "median");
    int complete = 1;
    for (int p = 0; p < PHASES; p++) {
        int64_t p99 = 0, worst = 0;
        for (int k = 0; k < 2; k++) {
            int n = atomic_load(&counts[k][p]);
            if (!k)
                complete = complete && n >= PHASE_MS * 9 / 10;
            if (n < 1) {
                median[k][p] = INT64_MAX;
                continue;
            }
            qsort(samples[k][p], (size_t)n, sizeof(int64_t), compare);
            median[k][p] = samples[k][p][n / 2];
            if (!k) {
                p99 = samples[k][p][n * 99 / 100];
                worst = samples[k][p][n - 1];
            }
        }
        printf("INFO %-34s %9lld %9lld %9lld | %9lld\n", names[p], (long long)(median[0][p] / 1000),
               (long long)(p99 / 1000), (long long)(worst / 1000),
               (long long)(median[1][p] / 1000));
    }
    printf("INFO filesystem operations completed by the clients: %lu while busy, %lu while one "
           "callback was stalled\n",
           busy, stalled);
    /* The priority-60 loop: no lost wake-ups, and a median within half a
     * millisecond of its quiet value in every filesystem state. */
    int steady = complete;
    for (int p = 1; p < PHASES; p++)
        steady = steady && median[0][p] <= median[0][0] + 500000;
    /* The contrast loop competes with the filesystem work. How much it is
     * delayed depends on how CPU-bound that work is, so it is reported only. */
    int worked = busy > 100 && stalled > 100;
    printf("%s the filesystem did real work at priority 10 on the loops' CPU\n",
           worked ? "PASS" : "FAIL");
    printf("%s the priority-60 loop keeps its typical timing while the filesystem is busy, "
           "stalled and killed\n",
           steady ? "PASS" : "FAIL");
    alarm(0);
    return steady && worked ? 0 : 1;
}
