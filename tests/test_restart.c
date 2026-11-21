/* SPDX-License-Identifier: MIT
 * qfuse-mount --restart: a filesystem process that dies is started again and
 * serves the same path; a requested stop, graceful or forced, stays stopped;
 * an unsupervised mount is not restarted. With --check, a command runs before
 * each restart and a failing one leaves the mount down, with the reason shown.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNTER "/data/qfuse/qfuse-mount"
#define HELLO "/data/qfuse/qfuse-hello"
/* Mirrors the head of the launcher's private record (src/mount.c). */
struct record_head {
    uint32_t magic, version, pid, channel;
};
static char root[] = "/data/qfuse-restart.XXXXXX";
static char state[512], mount[512];
static int failures, quiet;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL restart line %d: %s errno=%d\n", __LINE__, #x, errno);           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static uint64_t now(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static void verdict(int ok, const char *text)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", text);
    failures += !ok;
}
/* Runs the launcher; returns its exit code and optionally its standard output. */
static int run(const char *const argv[], char *out, size_t size)
{
    int fds[2];
    CHECK(!pipe(fds));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        if (quiet)
            dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        setenv("QFUSE_STATE_DIR", state, 1);
        const char *binary = getenv("QFUSE_MOUNT_BINARY");
        execv(binary ? binary : argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fds[1]);
    size_t used = 0;
    char sink[256];
    for (;;) {
        ssize_t n = read(fds[0], out && used + 1 < size ? out + used : sink,
                         out && used + 1 < size ? size - 1 - used : sizeof(sink));
        if (n <= 0)
            break;
        if (out && used + 1 < size)
            used += (size_t)n;
    }
    if (out)
        out[used] = 0;
    close(fds[0]);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
static int start(int restart)
{
    const char *supervised[] = {MOUNTER, "start", "--restart", mount, "--", HELLO, "-f", mount, NULL};
    const char *plain[] = {MOUNTER, "start", mount, "--", HELLO, "-f", mount, NULL};
    return run(restart ? supervised : plain, NULL, 0);
}
static int start_checked(const char *check)
{
    const char *argv[] = {MOUNTER, "start", "--restart", "--check", check, mount,
                          "--",    HELLO,   "-f",        mount,     NULL};
    return run(argv, NULL, 0);
}
static int stop(int force)
{
    const char *forced[] = {MOUNTER, "stop", "--force", mount, NULL};
    const char *graceful[] = {MOUNTER, "stop", mount, NULL};
    return run(force ? forced : graceful, NULL, 0);
}
static pid_t served_by(void)
{
    DIR *d = opendir(state);
    CHECK(d);
    struct dirent *e;
    pid_t pid = 0;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".state"))
            continue;
        char path[768];
        snprintf(path, sizeof(path), "%s/%s", state, e->d_name);
        struct record_head head;
        int fd = open(path, O_RDONLY);
        if (fd >= 0 && read(fd, &head, sizeof(head)) == (ssize_t)sizeof(head))
            pid = (pid_t)head.pid;
        if (fd >= 0)
            close(fd);
    }
    closedir(d);
    return pid;
}
static int serving(void)
{
    char path[768], text[32] = {0};
    snprintf(path, sizeof(path), "%s/hello", mount);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    return n > 0 && !strncmp(text, "Hello", 5);
}
/* Waits until the mount is served by a process other than `previous`. */
static int recovered(pid_t previous, uint64_t limit_ns, uint64_t *took)
{
    uint64_t started = now();
    while (now() - started < limit_ns) {
        pid_t current = served_by();
        if (current && current != previous && !kill(current, 0) && serving()) {
            *took = now() - started;
            return 1;
        }
        nap(20);
    }
    return 0;
}
/* Waits until `status` reports this many restarts: the supervisor has then
 * finished starting the new instance and is waiting on it again. */
static int restart_reported(unsigned count)
{
    char text[1024], want[64];
    const char *query[] = {MOUNTER, "status", mount, NULL};
    snprintf(want, sizeof(want), "restarted %u time(s)", count);
    for (int i = 0; i < 100; i++) {
        if (run(query, text, sizeof(text)) == 0 && strstr(text, want))
            return 1;
        nap(50);
    }
    return 0;
}
static int stays_down(void)
{
    for (int i = 0; i < 30; i++) {
        if (serving())
            return 0;
        nap(100);
    }
    return 1;
}
static void cleanup(void)
{
    quiet = 1; /* the mount is usually already stopped */
    if (mount[0])
        (void)stop(1);
    char path[768];
    DIR *d = opendir(state);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (e->d_name[0] != '.') {
                snprintf(path, sizeof(path), "%s/%s", state, e->d_name);
                unlink(path);
            }
        closedir(d);
    }
    rmdir(state);
    rmdir(mount);
    rmdir(root);
}
static void timeout_test(int n)
{
    (void)n;
    _exit(124);
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout_test);
    alarm(300);
    CHECK(mkdtemp(root));
    atexit(cleanup);
    snprintf(state, sizeof(state), "%s/run", root);
    snprintf(mount, sizeof(mount), "%s/mnt", root);
    CHECK(!mkdir(state, 0700) && !mkdir(mount, 0700));

    CHECK(start(1) == 0 && serving());
    pid_t first = served_by();
    CHECK(first > 0 && !kill(first, SIGKILL));
    uint64_t took = 0;
    int back = recovered(first, 10000000000ULL, &took);
    pid_t second = back ? served_by() : 0;
    char status[1024] = "";
    const char *query[] = {MOUNTER, "status", mount, NULL};
    /* The path is served a moment before the new instance is fully recorded. */
    int reported = 0;
    for (int i = 0; back && !reported && i < 40; i++) {
        reported = run(query, status, sizeof(status)) == 0 &&
                   strstr(status, "restarted 1 time(s)") != NULL;
        if (!reported)
            nap(50);
    }
    if (!back || !reported)
        fprintf(stderr, "recovered=%d status says: %s\n", back, status);
    verdict(back && reported,
            "a killed filesystem process is started again and serves the same path");
    if (back)
        printf("INFO path served again %llu ms after SIGKILL\n",
               (unsigned long long)(took / 1000000));

    int again = back && !kill(second, SIGKILL) && recovered(second, 10000000000ULL, &took);
    verdict(again, "a second kill is recovered as well");

    int stopped = again && stop(0) == 0 && stays_down();
    verdict(stopped, "a requested graceful stop is not undone by the supervisor");

    int forced = start(1) == 0 && serving() && stop(1) == 0 && stays_down();
    verdict(forced, "a forced stop is not undone by the supervisor");

    int plain = start(0) == 0 && serving();
    pid_t unsupervised = plain ? served_by() : 0;
    plain = plain && unsupervised > 0 && !kill(unsupervised, SIGKILL) && stays_down();
    verdict(plain, "without --restart a killed filesystem stays down");

    /* A check given with --check runs before each restart and decides it. */
    char ran[600], command[700];
    snprintf(ran, sizeof(ran), "%s/check-ran", root);
    snprintf(command, sizeof(command), "echo ran >> %s", ran);
    int checked = start_checked(command) == 0 && serving();
    struct stat st;
    int early = checked && !stat(ran, &st);
    pid_t guarded = checked ? served_by() : 0;
    checked = checked && guarded > 0 && !kill(guarded, SIGKILL) &&
              recovered(guarded, 10000000000ULL, &took);
    int once = checked && !stat(ran, &st) && st.st_size == 4;
    unlink(ran);
    verdict(checked && !early && once,
            "a check that passes runs once before the restart, and the path is served again");
    quiet = 1;
    (void)stop(0);
    (void)stays_down();
    quiet = 0;

    int refused = start_checked("echo volume damaged; exit 7") == 0 && serving();
    guarded = refused ? served_by() : 0;
    refused = refused && guarded > 0 && !kill(guarded, SIGKILL) && stays_down();
    int code = refused ? run(query, status, sizeof(status)) : -1;
    int explained = code == 3 && strstr(status, "check before restart failed (status 7)") != NULL;
    if (refused && !explained)
        fprintf(stderr, "status exit %d says: %s\n", code, status);
    int cleared = refused && stop(0) == 0 && start(0) == 0 && serving() && stop(0) == 0;
    verdict(refused && explained && cleared,
            "a check that fails keeps the filesystem down, status says why, and stop clears it");

    /* A stop while the check is still running ends the check and leaves no
     * state behind. */
    char check_pid[600];
    snprintf(check_pid, sizeof(check_pid), "%s/check-pid", root);
    snprintf(command, sizeof(command), "echo $$ > %s; sleep 30", check_pid);
    int slow = start_checked(command) == 0 && serving();
    guarded = slow ? served_by() : 0;
    slow = slow && guarded > 0 && !kill(guarded, SIGKILL);
    long checker = 0;
    for (int i = 0; slow && !checker && i < 100; i++) {
        FILE *f = fopen(check_pid, "r");
        if (!f || fscanf(f, "%ld", &checker) != 1)
            checker = 0;
        if (f)
            fclose(f);
        if (!checker)
            nap(50);
    }
    uint64_t stop_began = now();
    int ended = slow && checker > 1 && stop(0) == 0;
    uint64_t stop_took = (now() - stop_began) / 1000000;
    int check_gone = 0;
    for (int i = 0; ended && !check_gone && i < 40; i++) {
        check_gone = kill((pid_t)checker, 0) == -1 && errno == ESRCH;
        if (!check_gone)
            nap(50);
    }
    quiet = 1;
    int forgotten = ended && run(query, status, sizeof(status)) != 0 &&
                    strstr(status, "no valid managed mount") != NULL;
    quiet = 0;
    unlink(check_pid);
    if (slow && !(ended && check_gone && forgotten))
        fprintf(stderr, "stop=%d after %llu ms, check gone=%d, status says: %s\n", ended,
                (unsigned long long)stop_took, check_gone, status);
    int usable = ended && start(0) == 0 && serving() && stop(0) == 0;
    verdict(slow && ended && check_gone && forgotten && usable,
            "a stop during a running check ends the check and leaves no state behind");

    /* Six abnormal exits within a minute: the supervisor gives up and says so. */
    int looping = start(1) == 0 && serving();
    for (int i = 0; looping && i < 6; i++) {
        pid_t victim = served_by();
        looping = victim > 0 && !kill(victim, SIGKILL);
        if (looping && i < 5)
            looping = recovered(victim, 10000000000ULL, &took) && restart_reported((unsigned)i + 1);
        if (!looping)
            fprintf(stderr, "kill %d of 6 was not followed by a restart (pid %ld)\n", i + 1,
                    (long)victim);
    }
    int down = looping && stays_down();
    if (looping && !down)
        fprintf(stderr, "the filesystem was served again after the sixth kill\n");
    looping = down;
    code = looping ? run(query, status, sizeof(status)) : -1;
    int said = code == 3 && strstr(status, "more than five times") != NULL;
    if (looping && !said)
        fprintf(stderr, "status exit %d says: %s\n", code, status);
    cleared = looping && stop(0) == 0 && start(0) == 0 && serving() && stop(0) == 0;
    verdict(looping && said && cleared,
            "a filesystem that keeps dying is left down after five restarts, and status says so");

    /* A restart attempt that itself fails: the filesystem starts once and
     * refuses to start a second time. The mount is left down with the reason. */
    char started[600], script[2000];
    snprintf(started, sizeof(started), "%s/started-once", root);
    snprintf(script, sizeof(script),
             "if test -e %s; then exit 1; fi; : > %s; exec " HELLO " -f %s", started, started, mount);
    const char *fragile[] = {MOUNTER, "start", "--restart", mount, "--",
                             "/bin/sh", "-c",    script,      NULL};
    int single = run(fragile, NULL, 0) == 0 && serving();
    guarded = single ? served_by() : 0;
    single = single && guarded > 0 && !kill(guarded, SIGKILL) && stays_down();
    code = single ? run(query, status, sizeof(status)) : -1;
    said = code == 3 && strstr(status, "could not be started again") != NULL;
    if (single && !said)
        fprintf(stderr, "status exit %d says: %s\n", code, status);
    unlink(started);
    cleared = single && stop(0) == 0 && start(0) == 0 && serving() && stop(0) == 0;
    verdict(single && said && cleared,
            "a restart attempt that fails leaves the mount down, and status says so");
    alarm(0);
    return failures ? 1 : 0;
}
