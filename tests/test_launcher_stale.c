/* SPDX-License-Identifier: MIT
 * qfuse-mount start after the recorded instance died and its process and
 * channel identifiers came to belong to something else. Simulated by pointing
 * a dead mount's state record at a second, live QFuse instance.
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
/* Mirrors the launcher's private record layout (src/mount.c). */
struct record_head {
    uint32_t magic, version, pid, channel;
};
static char root[] = "/data/qfuse-stale.XXXXXX";
static char state[512], mount_a[512], mount_b[512];
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL launcher-stale line %d: %s errno=%d\n", __LINE__, #x, errno);    \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static int run(const char *const argv[])
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) {
            dup2(null, STDOUT_FILENO);
            close(null);
        }
        setenv("QFUSE_STATE_DIR", state, 1);
        const char *binary = getenv("QFUSE_MOUNT_BINARY");
        execv(binary ? binary : argv[0], (char *const *)argv);
        _exit(127);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
static int start(const char *mount)
{
    const char *argv[] = {MOUNTER, "start", mount, "--", HELLO, "-f", mount, NULL};
    return run(argv);
}
static void stop(const char *mount)
{
    const char *argv[] = {MOUNTER, "stop", "--force", mount, NULL};
    (void)run(argv);
}
/* Find the state record whose mount path matches. */
static int record_for(const char *mount, char out[768], struct record_head *head)
{
    DIR *d = opendir(state);
    CHECK(d);
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".state"))
            continue;
        char path[768];
        snprintf(path, sizeof(path), "%s/%s", state, e->d_name);
        int fd = open(path, O_RDONLY);
        CHECK(fd >= 0);
        char buffer[8192];
        ssize_t got = read(fd, buffer, sizeof(buffer));
        close(fd);
        if (got < (ssize_t)(sizeof(*head) + 16 + strlen(mount) + 1))
            continue;
        if (!strcmp(buffer + sizeof(*head) + 16, mount)) {
            memcpy(head, buffer, sizeof(*head));
            snprintf(out, 768, "%s", path);
            found = 1;
        }
    }
    closedir(d);
    return found;
}
static void cleanup(void)
{
    if (mount_a[0])
        stop(mount_a);
    if (mount_b[0])
        stop(mount_b);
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
    rmdir(mount_a);
    rmdir(mount_b);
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
    alarm(90);
    CHECK(mkdtemp(root));
    atexit(cleanup);
    snprintf(state, sizeof(state), "%s/run", root);
    snprintf(mount_a, sizeof(mount_a), "%s/a", root);
    snprintf(mount_b, sizeof(mount_b), "%s/b", root);
    CHECK(!mkdir(state, 0700) && !mkdir(mount_a, 0700) && !mkdir(mount_b, 0700));
    CHECK(start(mount_a) == 0 && start(mount_b) == 0);
    char record_a[768], record_b[768];
    struct record_head a, b;
    CHECK(record_for(mount_a, record_a, &a) && record_for(mount_b, record_b, &b));
    CHECK(a.pid != b.pid);
    /* Instance A dies without cleaning up its state. */
    CHECK(!kill((pid_t)a.pid, SIGKILL));
    for (int i = 0; i < 100 && !kill((pid_t)a.pid, 0); i++) {
        struct timespec t = {0, 50000000};
        nanosleep(&t, NULL);
    }
    /* Its identifiers now name a live process that is not A's instance. */
    int fd = open(record_a, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, &b.pid, sizeof(b.pid), offsetof(struct record_head, pid)) == sizeof(b.pid));
    CHECK(pwrite(fd, &b.channel, sizeof(b.channel), offsetof(struct record_head, channel)) ==
          sizeof(b.channel));
    CHECK(!close(fd));
    int restarted = start(mount_a) == 0;
    int entries = 0;
    DIR *served = restarted ? opendir(mount_a) : NULL;
    if (served) {
        struct dirent *e;
        while ((e = readdir(served)))
            entries += e->d_name[0] != '.';
        closedir(served);
    }
    int serving = entries > 0;
    char unused[768];
    struct record_head again;
    int survived = record_for(mount_b, unused, &again) && again.pid == b.pid && !kill(b.pid, 0);
    printf("%s start replaces a state record whose process now belongs to another instance\n",
           restarted && serving && survived ? "PASS" : "FAIL");
    if (!(restarted && serving && survived))
        fprintf(stderr, "restarted=%d serving=%d other-instance-intact=%d\n", restarted, serving,
                survived);
    alarm(0);
    return restarted && serving && survived ? 0 : 1;
}
