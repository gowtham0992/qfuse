/* SPDX-License-Identifier: MIT
 * Server-side deadline for important clients. A client can already protect
 * itself from a stalled filesystem with TimerTimeout() or a signal, but an
 * unmodified program that just calls read(), stat() or open() sets neither,
 * and waits for as long as the callback is stuck.
 *
 * With QFUSE_DEADLINE=30:50 a request from a client at priority 30 or above
 * must be answered with ETIMEDOUT about 50 ms after it arrived, whatever the
 * callback is doing, while a priority-10 client keeps waiting as before and
 * the mount keeps answering other requests. The control mounts the same
 * filesystem without the variable: the priority-40 read is still blocked
 * after half a second.
 *
 * The deadline must also hold on a busy system: with CPU-bound threads at
 * priority 20 on every CPU, which outrank the filesystem's own priority 10,
 * the priority-40 read() still gets ETIMEDOUT in the same window.
 *
 * With a priority ceiling the deadline must hold whether the request arrived
 * before or during load above the ceiling. And a mount told to stop while a
 * callback is stuck must leave the namespace at once, so that a new lookup
 * does not wait on a server that is only draining.
 *
 * The filesystem is busy_fs.c: reads of /stall*, getattr of /stallattr* and
 * open of /stallopen* block until the test ends. Each probe is a separate
 * process doing one plain POSIX call, with no timeout and no signal handler.
 */
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNT "/data/qfuse-deadline-mnt"
#define STATE "/data/qfuse-deadline-run"
#define DEADLINE_MS 50
/* The deadline is checked by a monitor thread; allow it and an emulated
 * guest's scheduling four more deadlines' worth, and no less than the
 * deadline itself. */
#define EARLIEST_MS 50
#define LATEST_MS 250
#define STILL_WAITING_MS 500
enum kind { READ, STAT, OPEN };
struct probe {
    int done, result, error;
    int64_t elapsed_ms;
};
static struct probe *probes;
static pid_t server, children[24];
static int child_count, launched;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL deadline line %d: %s errno=%d\n", __LINE__, #x, errno);          \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static int launcher(const char *verb)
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
            execl("/data/qfuse/qfuse-mount", "qfuse-mount", "start", "--deadline", "30:50", MOUNT,
                  "--", "/data/qfuse/qfuse-busy", "-f", "-o", "ro", MOUNT, NULL);
        else
            execl("/data/qfuse/qfuse-mount", "qfuse-mount", "stop", "--force", MOUNT, NULL);
        _exit(127);
    }
    int status;
    if (waitpid(child, &status, 0) != child)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static void end_children(void)
{
    for (int i = 0; i < child_count; i++) {
        kill(children[i], SIGKILL);
        waitpid(children[i], NULL, 0);
    }
    child_count = 0;
}
static void end_server(void)
{
    if (server > 0) {
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
        server = 0;
    }
}
static void cleanup(void)
{
    end_children();
    end_server();
    if (launched)
        launcher("stop");
    rmdir(MOUNT);
    rmdir(STATE);
}
static void timeout_test(int n)
{
    (void)n;
    for (int i = 0; i < child_count; i++)
        kill(children[i], SIGKILL);
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
/* One plain call in its own process, at PRIORITY; the result goes to SLOT. */
static void probe(int slot, enum kind kind, int priority, const char *name)
{
    memset(&probes[slot], 0, sizeof(probes[slot]));
    pid_t child = fork();
    CHECK(child >= 0);
    if (child) {
        children[child_count++] = child;
        return;
    }
    struct sched_param param = {.sched_priority = priority};
    if (sched_setscheduler(0, SCHED_RR, &param))
        _exit(1);
    char path[128], bytes[64];
    snprintf(path, sizeof(path), MOUNT "/%s", name);
    struct stat st;
    int fd = -1, result;
    if (kind == READ && (fd = open(path, O_RDONLY)) < 0)
        _exit(2);
    int64_t start = now_ms();
    errno = 0;
    if (kind == READ)
        result = (int)read(fd, bytes, sizeof(bytes));
    else if (kind == STAT)
        result = stat(path, &st);
    else
        result = open(path, O_RDONLY);
    probes[slot].error = errno;
    probes[slot].result = result;
    probes[slot].elapsed_ms = now_ms() - start;
    probes[slot].done = 1;
    _exit(0);
}
/* CPU-bound threads at PRIORITY, one per CPU, for MS milliseconds, in a child
 * process. Returns its pid. */
static int64_t hog_ms;
static void *spin(void *unused)
{
    (void)unused;
    int64_t end = now_ms() + hog_ms;
    while (now_ms() < end) {
    }
    return NULL;
}
static pid_t hog(int priority, int64_t ms)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (child)
        return child;
    hog_ms = ms;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t threads[64];
    pthread_attr_t attr;
    struct sched_param param = {.sched_priority = priority};
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &param);
    int n = 0;
    for (; n < cpus && n < 64; n++)
        if (pthread_create(&threads[n], &attr, spin, NULL))
            _exit(3);
    while (n--)
        pthread_join(threads[n], NULL);
    _exit(0);
}
static const char *server_ceiling;
static void start_server(const char *deadline)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        if (server_ceiling)
            setenv("QFUSE_MAX_PRIORITY", server_ceiling, 1);
        else
            unsetenv("QFUSE_MAX_PRIORITY");
        if (deadline)
            setenv("QFUSE_DEADLINE", deadline, 1);
        else
            unsetenv("QFUSE_DEADLINE");
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0)
            dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-busy", "busy-fs", "-f", "-o", "ro", MOUNT, NULL);
        _exit(127);
    }
}
static void wait_mounted(void)
{
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(MOUNT "/seen", &st))
            return;
        CHECK(i < 199);
        nap(100);
    }
}
static void wait_gone(void)
{
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (stat(MOUNT "/seen", &st))
            return;
        CHECK(i < 199);
        nap(50);
    }
}
static int timed_out(int slot)
{
    return probes[slot].done && probes[slot].result == -1 && probes[slot].error == ETIMEDOUT &&
           probes[slot].elapsed_ms >= EARLIEST_MS && probes[slot].elapsed_ms <= LATEST_MS;
}
static void report(const char *what, int slot)
{
    if (probes[slot].done)
        printf("INFO %-44s returned %d, errno %d (%s), after %lld ms\n", what, probes[slot].result,
               probes[slot].error, probes[slot].error ? strerror(probes[slot].error) : "none",
               (long long)probes[slot].elapsed_ms);
    else
        printf("INFO %-44s still waiting after %d ms\n", what, STILL_WAITING_MS);
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(120);
    probes = mmap(NULL, 24 * sizeof(*probes), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(probes != MAP_FAILED);
    CHECK((!mkdir(MOUNT, 0700) || errno == EEXIST) && (!mkdir(STATE, 0700) || errno == EEXIST));
    setenv("QFUSE_STATE_DIR", STATE, 1);
    unsetenv("QFUSE_BUSY_NOTIFY_FD");
    unsetenv("QFUSE_BUSY_RESUME_FD");

    /* Control: no deadline. */
    start_server(NULL);
    wait_mounted();
    probe(0, READ, 40, "stall-control");
    nap(STILL_WAITING_MS);
    int control = !probes[0].done;
    report("no deadline, priority-40 read()", 0);
    end_children();
    end_server();
    wait_gone();

    /* Priority 30 and above: 50 ms. */
    start_server("30:50");
    wait_mounted();
    probe(1, READ, 40, "stall-read");
    probe(2, STAT, 40, "stallattr-one");
    probe(3, OPEN, 40, "stallopen-one");
    probe(4, READ, 10, "stall-low");
    probe(5, READ, 30, "stall-edge");
    nap(STILL_WAITING_MS);
    report("deadline 30:50, priority-40 read()", 1);
    report("deadline 30:50, priority-40 stat()", 2);
    report("deadline 30:50, priority-40 open()", 3);
    report("deadline 30:50, priority-30 read()", 5);
    report("deadline 30:50, priority-10 read()", 4);
    int low_waits = !probes[4].done;
    /* Five callbacks are still stuck. The mount must still answer, in time. */
    struct sched_param high = {.sched_priority = 40}, normal = {.sched_priority = 10};
    char text[64] = {0};
    CHECK(!sched_setscheduler(0, SCHED_RR, &high));
    int64_t start = now_ms();
    int fd = open(MOUNT "/seen", O_RDONLY);
    int answered = fd >= 0 && read(fd, text, sizeof(text) - 1) > 0;
    int64_t took = now_ms() - start;
    if (fd >= 0)
        close(fd);
    CHECK(!sched_setscheduler(0, SCHED_RR, &normal));
    printf("INFO with five callbacks stuck, a priority-40 open and read of another file %s after "
           "%lld ms\n",
           answered ? "succeeded" : "failed", (long long)took);
    end_children();
    end_server();
    wait_gone();

    /* A busy system: priority-20 threads on every CPU, above the server's own
     * priority 10. This process runs above them to keep the test moving. */
    start_server("30:50");
    wait_mounted();
    struct sched_param above = {.sched_priority = 45}, back = {.sched_priority = 10};
    CHECK(!sched_setscheduler(0, SCHED_RR, &above));
    pid_t load = hog(20, 2 * STILL_WAITING_MS);
    nap(100);
    probe(7, READ, 40, "stall-busy");
    nap(STILL_WAITING_MS);
    report("deadline 30:50, priority-20 load, priority-40 read()", 7);
    CHECK(waitpid(load, NULL, 0) == load);
    CHECK(!sched_setscheduler(0, SCHED_RR, &back));
    end_children();
    end_server();
    wait_gone();

    /* A deadline with a priority ceiling. The filesystem's work is capped at
     * 20, but the deadline is the client's: a priority-40 read() stuck in a
     * callback must still get ETIMEDOUT while priority-25 threads keep every
     * CPU busy, above the ceiling: once when the read is received before the
     * load starts, once when the load is already running as it is sent. */
    server_ceiling = "20";
    start_server("30:400");
    wait_mounted();
    CHECK(!sched_setscheduler(0, SCHED_RR, &above));
    probe(8, READ, 40, "stall-ceiling");
    nap(100);
    load = hog(25, 2 * STILL_WAITING_MS + 400);
    nap(STILL_WAITING_MS + 400);
    report("max-priority 20, deadline 30:400, priority-25 load", 8);
    int64_t ceiling_ms = probes[8].elapsed_ms;
    int ceiling_ok = probes[8].done && probes[8].result == -1 && probes[8].error == ETIMEDOUT &&
                     ceiling_ms >= 400 && ceiling_ms <= 400 + LATEST_MS;
    CHECK(waitpid(load, NULL, 0) == load);
    load = hog(25, 2 * STILL_WAITING_MS + 400);
    nap(100);
    /* One call, sent while the load runs: a stat() whose getattr stalls. A
     * read would need an open first, and that open would meet the deadline
     * itself before the read was timed. */
    probe(9, STAT, 40, "stallattr-ceiling-loaded");
    nap(STILL_WAITING_MS + 400);
    report("same, load already running when stat() is sent", 9);
    int64_t loaded_ms = probes[9].elapsed_ms;
    int loaded_ok = probes[9].done && probes[9].result == -1 && probes[9].error == ETIMEDOUT &&
                    loaded_ms >= 400 && loaded_ms <= 400 + LATEST_MS;
    CHECK(waitpid(load, NULL, 0) == load);
    CHECK(!sched_setscheduler(0, SCHED_RR, &back));
    end_children();
    end_server();
    wait_gone();
    server_ceiling = NULL;

    /* Stop with a callback stuck: SIGTERM, then a new lookup on the mount.
     * The name must be gone, so the lookup reaches the directory underneath
     * (ENOENT) instead of waiting for a server that no longer receives. */
    start_server(NULL);
    wait_mounted();
    probe(10, READ, 40, "stall-stopping");
    nap(200);
    CHECK(!kill(server, SIGTERM));
    nap(300);
    probe(11, STAT, 40, "seen");
    nap(STILL_WAITING_MS);
    report("after SIGTERM with a stuck callback, stat()", 11);
    int left = probes[11].done && probes[11].result == -1 && probes[11].error == ENOENT;
    end_children();
    end_server();
    wait_gone();

    /* The same deadline through the launcher. */
    int started = launcher("start");
    launched = !started;
    if (launched) {
        wait_mounted();
        probe(6, READ, 40, "stall-launched");
        nap(STILL_WAITING_MS);
        end_children();
        CHECK(!launcher("stop"));
        launched = 0;
    } else
        memset(&probes[6], 0, sizeof(probes[6]));
    printf("INFO through the launcher: start exit status %d\n", started);
    report("qfuse-mount --deadline 30:50, priority-40 read()", 6);

    printf("%s without a deadline a priority-40 read() of a stalled file is still waiting after "
           "%d ms\n",
           control ? "PASS" : "FAIL", STILL_WAITING_MS);
    printf("%s with QFUSE_DEADLINE=30:50 a plain read() at priority 40 gets ETIMEDOUT between "
           "%d and %d ms\n",
           timed_out(1) ? "PASS" : "FAIL", EARLIEST_MS, LATEST_MS);
    printf("%s so do stat() and open(), which stall in getattr and in open\n",
           timed_out(2) && timed_out(3) ? "PASS" : "FAIL");
    printf("%s priority 30 itself has the deadline; a priority-10 read() is left waiting\n",
           timed_out(5) && low_waits ? "PASS" : "FAIL");
    int alive = answered && took <= LATEST_MS;
    printf("%s the mount still answers another file while five callbacks are stuck\n",
           alive ? "PASS" : "FAIL");
    int through = !started && timed_out(6);
    printf("%s qfuse-mount start --deadline 30:50 sets the same deadline\n",
           through ? "PASS" : "FAIL");
    printf("%s so it does with priority-20 threads keeping every CPU busy\n",
           timed_out(7) ? "PASS" : "FAIL");
    printf("%s with --max-priority 20 the deadline still holds while priority-25 threads keep every "
           "CPU busy\n",
           ceiling_ok ? "PASS" : "FAIL");
    printf("%s and while the load is already running when the request is sent\n",
           loaded_ok ? "PASS" : "FAIL");
    printf("%s a mount stopped while a callback is stuck leaves the namespace at once\n",
           left ? "PASS" : "FAIL");
    alarm(0);
    return control && timed_out(1) && timed_out(2) && timed_out(3) && timed_out(5) && timed_out(7) && ceiling_ok && loaded_ok && left && low_waits &&
                   alive && through
               ? 0
               : 1;
}
