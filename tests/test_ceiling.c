/* SPDX-License-Identifier: MIT
 * Priority ceiling for filesystem callbacks. A 1 kHz loop at priority 50
 * shares one CPU with a QFuse filesystem whose callbacks use the processor
 * (busy_fs.c) and with a client at priority 55 that reads from it.
 *
 * By default QNX runs a resource manager's work at the priority of the client
 * that asked for it, so the callbacks run at 55 and the priority-50 loop has
 * to wait for them: that is the control, and it shows the load is real. With
 * QFUSE_MAX_PRIORITY=20 the callbacks must run at no more than 20 whoever
 * asks, the loop must keep its timing, and a priority-10 client's callbacks
 * must still run at 10, not be raised to the ceiling.
 *
 * The ceiling is then set through the launcher (qfuse-mount start
 * --max-priority) and checked the same way.
 *
 * Same measuring rules as test_realtime.c: high-resolution timers where the
 * kernel grants them, verdicts on medians, an emulated target, and no
 * hardware latency claim.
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
#define MOUNT "/data/qfuse-ceiling-mnt"
#define STATE "/data/qfuse-ceiling-run"
#define PHASES 3
#define SAMPLES 4000
#define PHASE_MS 3000
#define PERIOD_NS 1000000
#define LOOP_PRIORITY 50
#define CLIENT_PRIORITY 55
#define CEILING 20
static const char *names[PHASES] = {"no filesystem activity", "priority-55 client, no ceiling",
                                    "priority-55 client, ceiling 20"};
struct shared {
    _Atomic int stop;
    _Atomic unsigned long operations;
};
static struct shared *shared;
static int64_t samples[PHASES][SAMPLES];
static _Atomic int counts[PHASES];
static _Atomic int phase = -1, loop_stop, fine_timers = 1;
static pid_t server, reader;
static int launched;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL ceiling line %d: %s errno=%d\n", __LINE__, #x, errno);           \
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
static int launcher(const char *verb, const char *option, const char *value)
{
    pid_t child = fork();
    if (child < 0)
        return -1;
    if (!child) {
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0) {
            dup2(quiet, STDOUT_FILENO);
            dup2(quiet, STDERR_FILENO);
        }
        if (!strcmp(verb, "start"))
            execl("/data/qfuse/qfuse-mount", "qfuse-mount", "start", option, value, MOUNT, "--",
                  "/data/qfuse/qfuse-busy", "-f", "-o", "ro", MOUNT, NULL);
        else
            execl("/data/qfuse/qfuse-mount", "qfuse-mount", verb, MOUNT, NULL);
        _exit(127);
    }
    int status;
    if (waitpid(child, &status, 0) != child)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static void cleanup(void)
{
    end(&reader);
    end(&server);
    if (launched)
        launcher("stop", NULL, NULL);
    rmdir(MOUNT);
    rmdir(STATE);
}
static void timeout_test(int n)
{
    (void)n;
    if (reader > 0)
        kill(reader, SIGKILL);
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
/* The 1 kHz loop, woken by a timer pulse; see test_realtime.c. */
static void *control_loop(void *unused)
{
    (void)unused;
    struct sched_param param = {.sched_priority = LOOP_PRIORITY};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param))
        return (void *)1;
    int channel = ChannelCreate(0);
    int connection = channel == -1 ? -1 : ConnectAttach(0, 0, channel, _NTO_SIDE_CHANNEL, 0);
    struct sigevent event;
    timer_t timer;
    if (connection == -1)
        return (void *)1;
    SIGEV_PULSE_INIT(&event, connection, LOOP_PRIORITY, 1, 0);
    if (timer_create(CLOCK_MONOTONIC, &event, &timer))
        return (void *)1;
    struct itimerspec fine = {.it_value = {0, 1}};
    if (timer_settime(timer, TIMER_TOLERANCE, &fine, NULL))
        atomic_store(&fine_timers, 0);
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
            int n = atomic_load(&counts[p]);
            if (n < SAMPLES) {
                samples[p][n] = late;
                atomic_store(&counts[p], n + 1);
            }
        }
        due += PERIOD_NS;
    }
    timer_delete(timer);
    return NULL;
}
/* A client that asks for 5 ms of filesystem work, rests 2 ms, and repeats. */
static void start_reader(int priority, const char *file)
{
    atomic_store(&shared->stop, 0);
    reader = fork();
    CHECK(reader >= 0);
    if (reader)
        return;
    struct sched_param param = {.sched_priority = priority};
    if (sched_setscheduler(0, SCHED_RR, &param))
        _exit(1);
    char bytes[64];
    int fd = -1;
    while (!atomic_load(&shared->stop)) {
        if (fd < 0)
            fd = open(file, O_RDONLY);
        if (fd >= 0 && pread(fd, bytes, sizeof(bytes), 0) > 0)
            atomic_fetch_add(&shared->operations, 1);
        else if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        nap(2);
    }
    _exit(0);
}
static void stop_reader(void)
{
    atomic_store(&shared->stop, 1);
    for (int i = 0; i < 2000 && waitpid(reader, NULL, WNOHANG) == 0; i++)
        nap(5);
    end(&reader);
}
static void start_server(const char *ceiling)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        struct sched_param normal = {.sched_priority = 10};
        sched_setscheduler(0, SCHED_RR, &normal);
        if (ceiling)
            setenv("QFUSE_MAX_PRIORITY", ceiling, 1);
        else
            unsetenv("QFUSE_MAX_PRIORITY");
        execl("/data/qfuse/qfuse-busy", "busy-fs", "-f", "-o", "ro", MOUNT, NULL);
        _exit(127);
    }
}
static void wait_mounted(void)
{
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(MOUNT "/work", &st))
            return;
        CHECK(i < 199);
        nap(100);
    }
}
static void wait_gone(void)
{
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (stat(MOUNT "/work", &st))
            return;
        CHECK(i < 199);
        nap(50);
    }
}
/* The priorities the filesystem's work ran at since it was mounted. */
static void seen(int *low, int *high, unsigned long *callbacks)
{
    char text[64] = {0};
    int fd = open(MOUNT "/seen", O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && !close(fd));
    CHECK(sscanf(text, "%d %d %lu", low, high, callbacks) == 3);
}
static int compare(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}
static unsigned long measure(int p)
{
    unsigned long before = atomic_load(&shared->operations);
    atomic_store(&phase, p);
    nap(PHASE_MS);
    atomic_store(&phase, -1);
    return atomic_load(&shared->operations) - before;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(120);
    CHECK(one_cpu(0) != -1);
    struct sched_param mine = {.sched_priority = 30};
    CHECK(!sched_setscheduler(0, SCHED_RR, &mine));
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    /* Longer than a time slice; with the client's 2 ms rest the filesystem
     * wants about 70% of the CPU. */
    setenv("QFUSE_BUSY_WORK_US", "5000", 1);
    /* The launcher keeps its records in a directory of this test's own. */
    CHECK((!mkdir(MOUNT, 0700) || errno == EEXIST) && (!mkdir(STATE, 0700) || errno == EEXIST));
    setenv("QFUSE_STATE_DIR", STATE, 1);
    pthread_t loop;
    CHECK(!pthread_create(&loop, NULL, control_loop, NULL));
    nap(200);
    measure(0);

    /* Control: no ceiling. */
    int low[3], high[3];
    unsigned long callbacks[3], reads[3];
    start_server(NULL);
    wait_mounted();
    start_reader(CLIENT_PRIORITY, MOUNT "/work0");
    nap(300);
    reads[0] = measure(1);
    stop_reader();
    seen(&low[0], &high[0], &callbacks[0]);
    end(&server);
    wait_gone();

    /* The ceiling, set in the filesystem's environment. */
    start_server("20");
    wait_mounted();
    start_reader(CLIENT_PRIORITY, MOUNT "/work0");
    nap(300);
    reads[1] = measure(2);
    stop_reader();
    seen(&low[1], &high[1], &callbacks[1]);
    /* A client below the ceiling keeps its own priority. */
    start_reader(10, MOUNT "/work1");
    nap(500);
    stop_reader();
    int low_after, high_after;
    unsigned long callbacks_after;
    seen(&low_after, &high_after, &callbacks_after);
    end(&server);
    wait_gone();

    atomic_store(&loop_stop, 1);
    void *loop_result;
    pthread_join(loop, &loop_result);
    CHECK(!loop_result);

    /* The ceiling, set through the launcher. */
    int started = launcher("start", "--max-priority", "20");
    launched = !started;
    if (launched) {
        wait_mounted();
        start_reader(CLIENT_PRIORITY, MOUNT "/work0");
        nap(500);
        stop_reader();
        seen(&low[2], &high[2], &callbacks[2]);
        reads[2] = callbacks[2];
        CHECK(!launcher("stop", NULL, NULL));
        launched = 0;
    } else
        low[2] = high[2] = -1, callbacks[2] = reads[2] = 0;

    int64_t median[PHASES];
    int complete[PHASES], late[PHASES], turns[PHASES];
    printf("INFO one 1 kHz loop at priority %d on CPU 0, sharing it with a filesystem whose "
           "callbacks use the processor for a priority-%d client; %s timers; lateness in "
           "microseconds\n",
           LOOP_PRIORITY, CLIENT_PRIORITY, atomic_load(&fine_timers) ? "high-resolution" : "1 ms tick");
    printf("INFO %-32s %9s %9s %9s %7s %9s\n", "phase", "median", "99th", "max", "turns",
           ">1 ms late");
    for (int p = 0; p < PHASES; p++) {
        int n = atomic_load(&counts[p]);
        complete[p] = n >= PHASE_MS * 9 / 10;
        CHECK(n > 0);
        qsort(samples[p], (size_t)n, sizeof(int64_t), compare);
        median[p] = samples[p][n / 2];
        /* A turn more than a period late had its own slot taken by catching
         * up; counting turns alone cannot show it. */
        turns[p] = n;
        late[p] = 0;
        for (int i = 0; i < n; i++)
            late[p] += samples[p][i] > PERIOD_NS;
        printf("INFO %-32s %9lld %9lld %9lld %7d %9d\n", names[p], (long long)(median[p] / 1000),
               (long long)(samples[p][n * 99 / 100] / 1000), (long long)(samples[p][n - 1] / 1000), n,
               late[p]);
    }
    printf("INFO without a ceiling: %lu reads, %lu callbacks at priority %d to %d\n", reads[0],
           callbacks[0], low[0], high[0]);
    printf("INFO with ceiling %d: %lu reads, %lu callbacks at priority %d to %d; after a "
           "priority-10 client also read, %lu callbacks at priority %d to %d\n",
           CEILING, reads[1], callbacks[1], low[1], high[1], callbacks_after, low_after, high_after);
    printf("INFO through the launcher: start exit status %d, %lu callbacks at priority %d to %d\n",
           started, callbacks[2], low[2], high[2]);

    /* The control: inherited priority 55 really does hold the loop up. */
    int control = reads[0] > 50 && low[0] == CLIENT_PRIORITY && high[0] == CLIENT_PRIORITY &&
                  median[1] >= median[0] + 1000000;
    printf("%s without a ceiling the callbacks run at the client's priority %d and the "
           "priority-%d loop falls behind\n",
           control ? "PASS" : "FAIL", CLIENT_PRIORITY, LOOP_PRIORITY);
    int capped = reads[1] > 50 && low[1] == CEILING && high[1] == CEILING;
    printf("%s with QFUSE_MAX_PRIORITY=%d the priority-%d client's callbacks run at %d\n",
           capped ? "PASS" : "FAIL", CEILING, CLIENT_PRIORITY, CEILING);
    int steady = capped && complete[2] && median[2] <= median[0] + 500000 &&
                 late[2] <= late[0] + turns[2] / 100;
    printf("%s with the ceiling the priority-%d loop keeps its quiet timing: median within 0.5 ms, "
           "and turns over 1 ms late within 1%% of the quiet phase's\n",
           steady ? "PASS" : "FAIL", LOOP_PRIORITY);
    int floor = callbacks_after > callbacks[1] + 20 && low_after == 10 && high_after == CEILING;
    printf("%s a priority-10 client's callbacks still run at 10: the ceiling does not raise "
           "anyone\n",
           floor ? "PASS" : "FAIL");
    int through = !started && callbacks[2] > 20 && low[2] == CEILING && high[2] == CEILING;
    printf("%s qfuse-mount start --max-priority %d sets the same ceiling\n",
           through ? "PASS" : "FAIL", CEILING);
    alarm(0);
    return control && capped && steady && floor && through ? 0 : 1;
}
