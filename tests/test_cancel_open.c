/* SPDX-License-Identifier: MIT
 * Interrupting a client while its open is inside a filesystem callback. Once
 * the client has stopped waiting, QFuse must start no new side effect on its
 * behalf, must release any handle the filesystem already opened or created,
 * and must not attach a descriptor that nobody holds.
 */
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "inflight_protocol.h"
#define MOUNT "/qfuse-cancel-open"
struct outcome {
    _Atomic int done;
    int result, error;
};
static struct outcome *shared;
static pid_t server, client;
static int notices[2], releases[2], failures;
static char root[] = "/data/qfuse-cancel.XXXXXX";
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL cancel-open line %d: %s errno=%d\n", __LINE__, #x, errno);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static uint64_t now(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static void pause_short(void)
{
    struct timespec t = {0, 2000000};
    nanosleep(&t, NULL);
}
static void reap(pid_t *p, int sig)
{
    if (*p > 0) {
        kill(*p, sig);
        waitpid(*p, NULL, 0);
        *p = 0;
    }
}
static void cleanup(void)
{
    reap(&client, SIGKILL);
    reap(&server, SIGKILL);
    char path[512];
    static const char *names[] = {"existing", "absent", "created"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        snprintf(path, sizeof(path), "%s/%s", root, names[i]);
        unlink(path);
    }
    rmdir(root);
}
static void timeout_test(int n)
{
    (void)n;
    if (client > 0)
        kill(client, SIGKILL);
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static void interrupt_handler(int n)
{
    (void)n;
}
static int wait_event(off_t marker, uint64_t limit_ns)
{
    uint64_t end = now() + limit_ns;
    struct qf_inflight_event e;
    while (now() < end) {
        ssize_t n = read(notices[0], &e, sizeof(e));
        if (n == (ssize_t)sizeof(e)) {
            if (e.offset == marker)
                return 1;
            continue;
        }
        CHECK(n < 0 && (errno == EAGAIN || errno == EINTR));
        pause_short();
    }
    return 0;
}
static void verdict(int ok, const char *text)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", text);
    failures += !ok;
}
/* One scenario: hold `operation` on `name`, interrupt the client's open, then
 * release the hold. Returns 1 if every common expectation held. */
static int scenario(const char *operation, const char *name, int flags, off_t marker,
                    int expect_release)
{
    char native[512], view[768];
    snprintf(native, sizeof(native), "%s/%s", root, name);
    snprintf(view, sizeof(view), MOUNT "%s", native);
    CHECK(!pipe(notices) && !pipe(releases));
    CHECK(fcntl(notices[0], F_SETFL, O_NONBLOCK) != -1);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        char a[32], b[32];
        snprintf(a, sizeof(a), "%d", notices[1]);
        snprintf(b, sizeof(b), "%d", releases[0]);
        setenv("QFUSE_INFLIGHT_NOTIFY_FD", a, 1);
        setenv("QFUSE_INFLIGHT_RELEASE_FD", b, 1);
        setenv("QFUSE_INFLIGHT_PATH", native, 1);
        setenv("QFUSE_INFLIGHT_OPERATION", operation, 1);
        setenv("QFUSE_RELEASE_NOTICE_PATH", native, 1);
        const char *binary = getenv("QFUSE_INFLIGHT_BINARY");
        execl(binary ? binary : "/data/qfuse/qfuse-inflight", "inflight", "-f", MOUNT, NULL);
        _exit(127);
    }
    char ready[768];
    snprintf(ready, sizeof(ready), MOUNT "%s", root);
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(ready, &st))
            break;
        CHECK(i < 199);
        struct timespec t = {0, 100000000};
        nanosleep(&t, NULL);
    }
    memset(shared, 0, sizeof(*shared));
    client = fork();
    CHECK(client >= 0);
    if (!client) {
        struct sigaction action = {0};
        action.sa_handler = interrupt_handler;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL))
            _exit(3);
        errno = 0;
        int fd = open(view, flags, 0644);
        shared->error = errno;
        shared->result = fd;
        atomic_store(&shared->done, 1);
        if (fd >= 0)
            close(fd);
        _exit(0);
    }
    int held = wait_event(marker, 10000000000ULL);
    CHECK(held);
    CHECK(!kill(client, SIGUSR1));
    uint64_t end = now() + 2000000000ULL;
    while (!atomic_load(&shared->done) && now() < end)
        pause_short();
    int interrupted = atomic_load(&shared->done) && shared->result == -1 && shared->error == EINTR;
    if (!interrupted)
        fprintf(stderr, "%s: client done=%d result=%d errno=%d\n", operation,
                atomic_load(&shared->done), shared->result, shared->error);
    reap(&client, SIGKILL);
    /* Let the held callback and any later callback on this path proceed. */
    char bytes[16];
    memset(bytes, 'x', sizeof(bytes));
    CHECK(write(releases[1], bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
    int released = !expect_release || wait_event(-3, 5000000000ULL);
    struct timespec settle = {0, 500000000};
    nanosleep(&settle, NULL);
    errno = 0;
    int unmounted = !umount(MOUNT, 0);
    int unmount_error = errno;
    if (!released || !unmounted)
        fprintf(stderr, "%s: release notice=%d umount=%d errno=%d\n", operation, released,
                unmounted, unmount_error);
    int status = 0;
    end = now() + 5000000000ULL;
    while (unmounted && now() < end && waitpid(server, &status, WNOHANG) != server)
        pause_short();
    reap(&server, SIGKILL);
    close(notices[0]);
    close(notices[1]);
    close(releases[0]);
    close(releases[1]);
    return interrupted && released && unmounted;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(120);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(mkdtemp(root) && !chmod(root, 0755));
    char native[512];
    snprintf(native, sizeof(native), "%s/existing", root);
    int fd = open(native, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4 && !close(fd));

    int ok = scenario("getattr", "absent", O_CREAT | O_WRONLY, -8, 0);
    struct stat st;
    snprintf(native, sizeof(native), "%s/absent", root);
    int absent = lstat(native, &st) == -1 && errno == ENOENT;
    if (!absent)
        fprintf(stderr, "getattr: the file was created after the client was interrupted\n");
    verdict(ok && absent, "an open interrupted before its create creates nothing afterwards");

    ok = scenario("create", "created", O_CREAT | O_WRONLY, -7, 1);
    verdict(ok, "an open interrupted inside create releases the created handle and attaches "
                "no descriptor");

    ok = scenario("open", "existing", O_RDONLY, -6, 1);
    verdict(ok, "an open interrupted inside the filesystem's open releases its handle and "
                "attaches no descriptor");
    alarm(0);
    return failures ? 1 : 0;
}
