/* SPDX-License-Identifier: MIT
 * Events in the QNX system log. A supervised mount with a deadline and a
 * check is driven through one of each event, and `slog2info -b qfuse` must
 * show them: the mount, a deadline reply naming the client, the kill, the
 * check's verdict, the restart and the requested stop.
 *
 * The filesystem process's own lines are read while it is alive, because
 * slogger2 may drop a buffer set when its process ends.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNT "/data/qfuse-events-mnt"
#define STATE "/data/qfuse-events-run"
static int launched;
static char log_text[32768];
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL events line %d: %s errno=%d\n", __LINE__, #x, errno);            \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static int run(const char *command)
{
    int status = system(command);
    return status == -1 || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
}
static void cleanup(void)
{
    if (launched)
        run("/data/qfuse/qfuse-mount stop --force " MOUNT " >/dev/null 2>&1");
    rmdir(MOUNT);
    rmdir(STATE);
}
static void timeout_test(int n)
{
    (void)n;
    _exit(124);
}
static int served(void)
{
    struct stat st;
    return !stat(MOUNT "/seen", &st);
}
static void wait_served(void)
{
    for (int i = 0; i < 200 && !served(); i++) {
        CHECK(i < 199);
        nap(50);
    }
}
/* Append what slog2info shows for our buffer sets to log_text. */
static void read_log(void)
{
    FILE *pipe = popen("slog2info -b qfuse 2>/dev/null", "r");
    CHECK(pipe);
    size_t used = strlen(log_text);
    size_t n = fread(log_text + used, 1, sizeof(log_text) - used - 1, pipe);
    log_text[used + n] = 0;
    pclose(pipe);
}
static int logged(const char *label, const char *first, const char *second)
{
    int found = 0;
    for (char *line = log_text; line && *line && !found;) {
        char *end = strchr(line, '\n');
        size_t size = end ? (size_t)(end - line) : strlen(line);
        char copy[512];
        if (size >= sizeof(copy))
            size = sizeof(copy) - 1;
        memcpy(copy, line, size);
        copy[size] = 0;
        if (strstr(copy, MOUNT) && strstr(copy, first) && (!second || strstr(copy, second))) {
            found = 1;
            char *text = strstr(copy, MOUNT);
            printf("INFO %s\n", text);
        }
        line = end ? end + 1 : NULL;
    }
    printf("%s the system log has %s\n", found ? "PASS" : "FAIL", label);
    return found;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(120);
    CHECK((!mkdir(MOUNT, 0700) || errno == EEXIST) && (!mkdir(STATE, 0700) || errno == EEXIST));
    setenv("QFUSE_STATE_DIR", STATE, 1);
    unsetenv("QFUSE_BUSY_NOTIFY_FD");
    unsetenv("QFUSE_BUSY_RESUME_FD");
    run("slog2info -c -b qfuse >/dev/null 2>&1");
    CHECK(!run("/data/qfuse/qfuse-mount start --max-priority 20 --deadline 30:50 --restart "
               "--check true " MOUNT " -- /data/qfuse/qfuse-busy -f -o ro " MOUNT
               " >/dev/null 2>&1"));
    launched = 1;
    wait_served();

    /* A priority-40 read of a stalled file runs into the deadline. */
    pid_t reader = fork();
    CHECK(reader >= 0);
    if (!reader) {
        struct sched_param param = {.sched_priority = 40};
        char bytes[64];
        int fd = open(MOUNT "/stall-events", O_RDONLY);
        if (fd < 0 || sched_setscheduler(0, SCHED_RR, &param))
            _exit(2);
        _exit(read(fd, bytes, sizeof(bytes)) == -1 && errno == ETIMEDOUT ? 0 : 1);
    }
    int status;
    CHECK(waitpid(reader, &status, 0) == reader && WIFEXITED(status) && !WEXITSTATUS(status));
    nap(100);
    read_log();

    /* Kill the filesystem; the supervisor checks and restarts it. */
    CHECK(!run("slay -f -s KILL qfuse-busy >/dev/null 2>&1") || 1);
    nap(50);
    for (int i = 0; i < 200; i++) {
        if (served() && !run("/data/qfuse/qfuse-mount status " MOUNT " 2>/dev/null | grep -q "
                              "'restarted 1 time'"))
            break;
        CHECK(i < 199);
        nap(50);
    }
    CHECK(!run("/data/qfuse/qfuse-mount stop " MOUNT " >/dev/null 2>&1"));
    launched = 0;
    nap(200);
    read_log();

    char client[64];
    snprintf(client, sizeof(client), "client pid %d at priority 40", (int)reader);
    int ok = logged("the mount with its ceiling and deadline", "mounted read-only",
                    "priority ceiling 20; deadline 50 ms for priority 30");
    ok &= logged("the deadline reply, naming the client and its priority", "got ETIMEDOUT", client);
    ok &= logged("the kill", "was ended by signal 9", NULL);
    ok &= logged("the check's verdict", "check before restart passed", NULL);
    ok &= logged("the restart and how long it took", "served again by pid", "(restart 1)");
    ok &= logged("the requested stop", "after a requested stop", NULL);
    alarm(0);
    return ok ? 0 : 1;
}
