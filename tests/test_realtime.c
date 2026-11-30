/* SPDX-License-Identifier: MIT
 * Priority isolation on one CPU. Two identical 1 kHz loops, one at priority 60
 * and one at priority 10, share a single CPU with a QFuse filesystem whose
 * callbacks use the processor (busy_fs.c) and with its priority-10 clients.
 *
 * QNX runs a resource manager's work at the priority of the client that asked
 * for it, and QFuse keeps that: the callbacks run at priority 10. So the
 * priority-10 loop has to take turns with the filesystem and falls behind,
 * while the priority-60 loop preempts it and must keep its timing whether the
 * filesystem is busy, has a callback stalled, or is killed. The priority-10
 * loop is the control: it shows the load was real and on the same CPU.
 *
 * The loops use high-resolution timers where the kernel grants them, so
 * lateness is not rounded to the 1 ms tick. This is a functional check on an
 * emulated target. Verdicts use medians; the 99th percentile and maximum are
 * printed but not judged, because on an emulator they follow the host's
 * scheduling of the virtual CPU. None of this is a hardware latency figure.
 */
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>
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
#define MOUNT "/qfuse-realtime"
#define PHASES 4
#define SAMPLES 4000
#define CLIENTS 4
#define PHASE_MS 3000
#define PERIOD_NS 1000000
static const char *names[PHASES] = {"no filesystem activity", "filesystem busy (4 clients)",
                                    "one callback stalled, others busy", "filesystem killed"};
struct shared {
    _Atomic int stop;
    _Atomic unsigned long operations;
};
static struct shared *shared;
/* [0] is the priority-60 loop, [1] the priority-10 loop. */
static int64_t samples[2][PHASES][SAMPLES];
static _Atomic int counts[2][PHASES];
static _Atomic int phase = -1, loop_stop, fine_timers = 1;
static pid_t server, holder, clients[CLIENTS];
static int notices[2], releases[2];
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
/* One 1 kHz loop, woken by a timer pulse. */
static void *control_loop(void *which)
{
    int peer = which != NULL, priority = peer ? 10 : 60;
    struct sched_param param = {.sched_priority = priority};
    if (pthread_setschedparam(pthread_self(), peer ? SCHED_RR : SCHED_FIFO, &param))
        return (void *)1;
    int channel = ChannelCreate(0);
    int connection = channel == -1 ? -1 : ConnectAttach(0, 0, channel, _NTO_SIDE_CHANNEL, 0);
    struct sigevent event;
    timer_t timer;
    if (connection == -1)
        return (void *)1;
    SIGEV_PULSE_INIT(&event, connection, priority, 1, 0);
    if (timer_create(CLOCK_MONOTONIC, &event, &timer))
        return (void *)1;
    /* A tolerance below the tick asks for a high-resolution timer. */
    struct itimerspec fine = {.it_value = {0, 1}};
    if (timer_settime(timer, TIMER_TOLERANCE, &fine, NULL))
        atomic_store(&fine_timers, 0);
    /* Each turn asks to run at the next millisecond boundary and records how
     * long after it the loop actually ran. A loop that fell behind runs its
     * overdue turns as soon as it gets the processor. */
    struct _pulse pulse;
    int64_t due = now() + PERIOD_NS;
    while (!atomic_load(&loop_stop)) {
        struct itimerspec at = {.it_value = {due / 1000000000LL, due % 1000000000LL}};
        if (timer_settime(timer, TIMER_ABSTIME, &at, NULL) ||
            MsgReceivePulse(channel, &pulse, sizeof(pulse), NULL) == -1)
            return (void *)1;
        int64_t late = now() - due;
        int p = atomic_load(&phase);
        if (p >= 0) {
            int n = atomic_load(&counts[peer][p]);
            if (n < SAMPLES) {
                samples[peer][p][n] = late;
                atomic_store(&counts[peer][p], n + 1);
            }
        }
        due += PERIOD_NS;
    }
    timer_delete(timer);
    return NULL;
}
/* Each client reads its own file, so their callbacks run at the same time. */
static void client(int id)
{
    char bytes[64], path[64];
    snprintf(path, sizeof(path), MOUNT "/work%d", id);
    int fd = -1;
    while (!atomic_load(&shared->stop)) {
        if (fd < 0)
            fd = open(path, O_RDONLY);
        if (fd >= 0 && pread(fd, bytes, sizeof(bytes), 0) > 0) {
            atomic_fetch_add(&shared->operations, 1);
            continue;
        }
        /* A client that gets an error retries, but does not spin. */
        if (fd >= 0)
            close(fd);
        fd = -1;
        nap(1);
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
    pthread_t loop, contrast;
    CHECK(!pthread_create(&loop, NULL, control_loop, NULL));
    CHECK(!pthread_create(&contrast, NULL, control_loop, &contrast));
    nap(200);
    measure(0);

    CHECK(!pipe(notices) && !pipe(releases));
    CHECK(fcntl(notices[0], F_SETFL, O_NONBLOCK) != -1);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        struct sched_param normal = {.sched_priority = 10};
        sched_setscheduler(0, SCHED_RR, &normal);
        char a[32], b[32];
        snprintf(a, sizeof(a), "%d", notices[1]);
        snprintf(b, sizeof(b), "%d", releases[0]);
        setenv("QFUSE_BUSY_NOTIFY_FD", a, 1);
        setenv("QFUSE_BUSY_RESUME_FD", b, 1);
        /* Longer than a round-robin time slice, so equal-priority threads wait. */
        setenv("QFUSE_BUSY_WORK_US", "5000", 1);
        execl("/data/qfuse/qfuse-busy", "busy-fs", "-f", "-o", "ro", MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(MOUNT "/work", &st))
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
        char byte[64];
        int fd = open(MOUNT "/stall", O_RDONLY);
        if (fd >= 0)
            (void)pread(fd, byte, sizeof(byte), 0);
        _exit(0);
    }
    char entered_byte;
    int entered = 0;
    for (int i = 0; i < 5000 && !entered; i++) {
        entered = read(notices[0], &entered_byte, 1) == 1;
        if (!entered)
            nap(2);
    }
    CHECK(entered);
    before = atomic_load(&shared->operations);
    measure(2);
    unsigned long stalled = atomic_load(&shared->operations) - before;

    /* The priorities the filesystem's work actually ran at. */
    char seen[64] = {0};
    int low = -1, high = -1;
    unsigned long callbacks = 0;
    int fd = open(MOUNT "/seen", O_RDONLY);
    CHECK(fd >= 0 && read(fd, seen, sizeof(seen) - 1) > 0 && !close(fd));
    CHECK(sscanf(seen, "%d %d %lu", &low, &high, &callbacks) == 3);

    CHECK(!kill(server, SIGKILL));
    waitpid(server, NULL, 0);
    server = 0;
    measure(3);

    atomic_store(&shared->stop, 1);
    atomic_store(&loop_stop, 1);
    void *loop_result, *contrast_result;
    pthread_join(loop, &loop_result);
    pthread_join(contrast, &contrast_result);
    CHECK(!loop_result && !contrast_result);
    for (int i = 0; i < CLIENTS; i++)
        end(&clients[i]);
    end(&holder);

    int64_t median[2][PHASES];
    printf("INFO two 1 kHz loops on CPU 0, sharing it with a filesystem whose callbacks use the "
           "processor and with its priority-10 clients; %s timers; lateness in microseconds\n",
           atomic_load(&fine_timers) ? "high-resolution" : "1 ms tick");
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
    printf("INFO turns completed by the priority-60 loop in each %d ms phase: %d, %d, %d, %d\n",
           PHASE_MS, atomic_load(&counts[0][0]), atomic_load(&counts[0][1]),
           atomic_load(&counts[0][2]), atomic_load(&counts[0][3]));
    /* Turns that caught up after missing their own slot. */
    int late[PHASES];
    for (int p = 0; p < PHASES; p++) {
        late[p] = 0;
        for (int i = 0; i < atomic_load(&counts[0][p]); i++)
            late[p] += samples[0][p][i] > PERIOD_NS;
    }
    printf("INFO priority-60 turns more than 1 ms late in each phase: %d, %d, %d, %d\n", late[0],
           late[1], late[2], late[3]);
    printf("INFO filesystem reads completed: %lu while busy, %lu while one callback was stalled; "
           "%lu callbacks ran at priority %d to %d\n",
           busy, stalled, callbacks, low, high);
    int inherited = callbacks > 100 && low == 10 && high == 10;
    printf("%s the filesystem's callbacks ran at their clients' priority\n",
           inherited ? "PASS" : "FAIL");
    /* The control: with the filesystem busy, the priority-10 loop is at least
     * a millisecond later than when the system was quiet. */
    int loaded = busy > 100 && stalled > 100 && median[1][1] >= median[1][0] + 1000000 &&
                 median[1][2] >= median[1][0] + 1000000;
    printf("%s the load is real: the priority-10 loop on the same CPU falls behind while the "
           "filesystem is busy\n",
           loaded ? "PASS" : "FAIL");
    /* The priority-60 loop: no lost wake-ups, and a median within half a
     * millisecond of its quiet value in every filesystem state. */
    int steady = complete;
    for (int p = 1; p < PHASES; p++)
        steady = steady && median[0][p] <= median[0][0] + 500000;
    printf("%s the priority-60 loop keeps its timing while the filesystem is busy, stalled and "
           "killed\n",
           steady ? "PASS" : "FAIL");
    alarm(0);
    return inherited && loaded && steady ? 0 : 1;
}
