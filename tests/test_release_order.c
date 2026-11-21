/* SPDX-License-Identifier: MIT
 * A filesystem must never be asked to remove or replace a file whose handle it
 * has not yet been told to release: libfuse guarantees it, and drivers such as
 * the exFAT one abort when it is violated. A client's close returns before the
 * release callback runs, so close-then-unlink is the sequence that tests it.
 * The fixture filesystem counts violations and can make release slow.
 */
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNT "/qfuse-order"
static pid_t server;
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL release-order line %d: %s errno=%d\n", __LINE__, #x, errno);     \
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
static void stop(void)
{
    if (server > 0) {
        kill(server, SIGTERM);
        waitpid(server, NULL, 0);
        server = 0;
    }
}
static void nothing(int n)
{
    (void)n;
}
static void timeout(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static void start(const char *release_ms)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        setenv("QFUSE_ORDER_RELEASE_MS", release_ms, 1);
        int quiet = open("/dev/null", O_WRONLY);
        dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-order", "order-fs", "-f", MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(MOUNT "/violations", &st))
            return;
        nap(50);
    }
    CHECK(!"fixture filesystem did not start");
}
static unsigned violations(void)
{
    char text[32] = {0};
    int fd = open(MOUNT "/violations", O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && !close(fd));
    return (unsigned)strtoul(text, NULL, 10);
}
/* Entries other than the report file; hidden names count too. */
static unsigned leftovers(void)
{
    DIR *d = opendir(MOUNT);
    CHECK(d);
    struct dirent *e;
    unsigned n = 0;
    while ((e = readdir(d)))
        n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && strcmp(e->d_name, "violations");
    closedir(d);
    return n;
}
static int settles_empty(long limit_ms)
{
    for (long waited = 0; waited <= limit_ms; waited += 20) {
        if (!leftovers())
            return 1;
        nap(20);
    }
    return 0;
}
static int make(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (fd < 0 || write(fd, "data", 4) != 4)
        return -1;
    return fd;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout);
    alarm(180);
    atexit(stop);

    /* Every release takes 20 ms: an unlink sent right after close always
     * arrives while the filesystem still holds the handle. */
    start("20");
    uint64_t pairs_began = now();
    pid_t clients[3];
    for (int c = 0; c < 3; c++) {
        clients[c] = fork();
        CHECK(clients[c] >= 0);
        if (!clients[c]) {
            for (int i = 0; i < 20; i++) {
                char path[64];
                snprintf(path, sizeof(path), MOUNT "/client-%d-%d", c, i);
                int fd = make(path);
                if (fd < 0 || close(fd) || unlink(path))
                    _exit(1);
            }
            _exit(0);
        }
    }
    int clean = 1;
    for (int c = 0; c < 3; c++) {
        int status;
        CHECK(waitpid(clients[c], &status, 0) == clients[c]);
        clean &= WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    uint64_t pairs_took = (now() - pairs_began) / 1000000;
    int empty = settles_empty(3000);
    unsigned seen = violations(), before = seen;
    if (seen)
        fprintf(stderr, "filesystem saw %u of 60 removals arrive for a file it still had open\n",
                seen);
    verdict(clean && empty && !seen,
            "close then unlink: the filesystem is never asked to remove a file it still holds");
    printf("INFO 60 close-then-unlink pairs by three clients took %llu ms with 20 ms releases\n",
           (unsigned long long)pairs_took);

    int a = make(MOUNT "/a"), b = make(MOUNT "/b");
    CHECK(a >= 0 && b >= 0 && !close(a) && !close(b));
    int replaced = !rename(MOUNT "/a", MOUNT "/b");
    struct stat st;
    replaced = replaced && stat(MOUNT "/a", &st) < 0 && errno == ENOENT && !stat(MOUNT "/b", &st);
    replaced = replaced && !unlink(MOUNT "/b") && settles_empty(3000);
    seen = violations() - before;
    before += seen;
    verdict(replaced && !seen,
            "close then rename over: the replaced file is released before it is replaced");

    int fd = make(MOUNT "/held");
    CHECK(fd >= 0);
    int held = !unlink(MOUNT "/held") && stat(MOUNT "/held", &st) < 0 && errno == ENOENT;
    char back[4] = {0};
    held = held && !fstat(fd, &st) && st.st_nlink == 0 && pread(fd, back, 4, 0) == 4 &&
           !memcmp(back, "data", 4) && pwrite(fd, "more", 4, 4) == 4;
    held = held && !close(fd) && settles_empty(3000);
    seen = violations() - before;
    verdict(held && !seen, "unlink while open: the descriptor keeps working and the file is "
                           "removed after its release");
    stop();

    /* Releases run one at a time. While a slow one is in progress, the release
     * of a second file stays queued for longer than an unlink waits for it. The
     * name must still go at once, and the removal must still follow the release. */
    start("400");
    int first = make(MOUNT "/first"), second = make(MOUNT "/second");
    CHECK(first >= 0 && second >= 0 && !close(first) && !close(second));
    uint64_t began = now();
    int queued = !unlink(MOUNT "/second");
    uint64_t took = now() - began;
    queued = queued && stat(MOUNT "/second", &st) < 0 && errno == ENOENT;
    queued = queued && !unlink(MOUNT "/first") && settles_empty(5000);
    seen = violations();
    verdict(queued && !seen, "queued release: the name goes at once, and the removal still "
                             "follows the release");
    printf("INFO unlink returned after %llu ms with its file's release queued behind a 400 ms one\n",
           (unsigned long long)(took / 1000000));

    /* The wait for a release is the client's wait: a client interrupted by a
     * signal after 20 ms is let go then, not when the wait would have ended.
     * (A kernel timeout would not do here: unlink() resolves the path with
     * the path manager first, and a timeout covers one kernel call only.) */
    int third = make(MOUNT "/third");
    CHECK(third >= 0 && !close(third));
    struct sigaction wake = {0};
    wake.sa_handler = nothing;
    CHECK(!sigaction(SIGUSR1, &wake, NULL));
    timer_t alarm_clock;
    struct sigevent event;
    SIGEV_SIGNAL_INIT(&event, SIGUSR1);
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &alarm_clock));
    struct itimerspec after = {.it_value = {0, 20000000}};
    began = now();
    CHECK(!timer_settime(alarm_clock, 0, &after, NULL));
    errno = 0;
    int gave_up = unlink(MOUNT "/third") == -1 && errno == EINTR;
    int unlink_errno = errno;
    took = now() - began;
    timer_delete(alarm_clock);
    printf("INFO an unlink interrupted after 20 ms returned after %llu ms with errno %d while "
           "its file's 400 ms release was running\n",
           (unsigned long long)(took / 1000000), unlink_errno);
    verdict(gave_up && took < 70000000ULL,
            "interruption: a client waiting for a release is let go when it is interrupted");
    /* The file is still there or already removed; either way it must settle. */
    if (unlink(MOUNT "/third") && errno != ENOENT)
        CHECK(!"cleanup of the third file");
    CHECK(settles_empty(5000) && !violations());
    alarm(0);
    return failures ? 1 : 0;
}
