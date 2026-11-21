/* SPDX-License-Identifier: MIT
 * Set-user-ID and set-group-ID bits requested by an unprivileged client.
 * The server runs as root and carries out chmod and create on the client's
 * behalf, so it must not hand the filesystem more than the native filesystem
 * would grant the same client. Each operation is done twice by the same
 * unprivileged user, on the native filesystem and through a passthrough mount
 * of the same directory, and the resulting modes and owners, read natively,
 * must be the same.
 *   1. chmod 02755 on a file the user owns but whose group it is not in.
 *   2. chmod 04755 on a file the user owns.
 *   3. open(O_CREAT) with mode 06755.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNT "/qfuse-modes"
#define USER 21004
static pid_t server;
static char folder[] = "/data/qfuse-modes.XXXXXX";
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL modes line %d: %s errno=%d\n", __LINE__, #x, errno);             \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static void cleanup(void)
{
    if (server > 0) {
        kill(server, SIGTERM);
        waitpid(server, NULL, 0);
    }
    char command[600];
    snprintf(command, sizeof(command), "rm -rf %s", folder);
    if (system(command)) {
    }
}
static void timeout(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
/* Runs `action` as the unprivileged user; returns its errno, 0 for success. */
static int as_user(int (*action)(const char *), const char *path)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (setgroups(0, NULL) || setgid(USER) || setuid(USER))
            _exit(200);
        _exit(action(path) ? (errno & 0x7f) : 0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) != 200);
    return WEXITSTATUS(status);
}
static int setgid_bit(const char *path)
{
    return chmod(path, 02755);
}
static int setuid_bit(const char *path)
{
    return chmod(path, 04755);
}
static int create_special(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 06755);
    return fd < 0 ? -1 : close(fd);
}
/* One operation, natively and through the mount; compares what resulted. */
static void compare(const char *what, int (*action)(const char *), const char *name, int prepare,
                    gid_t group)
{
    char native[2][200], through[440];
    struct stat st[2];
    int error[2];
    for (int side = 0; side < 2; side++) {
        snprintf(native[side], sizeof(native[side]), "%s/%s-%s", folder, name,
                 side ? "mounted" : "native");
        if (prepare) {
            int fd = open(native[side], O_CREAT | O_EXCL | O_WRONLY, 0644);
            CHECK(fd >= 0 && !close(fd) && !chown(native[side], USER, group));
        }
        snprintf(through, sizeof(through), MOUNT "%s", native[side]);
        error[side] = as_user(action, side ? through : native[side]);
        if (stat(native[side], &st[side])) {
            CHECK(errno == ENOENT);
            memset(&st[side], 0, sizeof(st[side]));
        }
    }
    int same = error[0] == error[1] && (st[0].st_mode & 07777) == (st[1].st_mode & 07777) &&
               st[0].st_uid == st[1].st_uid && st[0].st_gid == st[1].st_gid;
    printf("INFO %s: native errno %d mode %04o owner %d:%d; through the mount errno %d mode %04o "
           "owner %d:%d\n",
           what, error[0], (unsigned)(st[0].st_mode & 07777), (int)st[0].st_uid, (int)st[0].st_gid,
           error[1], (unsigned)(st[1].st_mode & 07777), (int)st[1].st_uid, (int)st[1].st_gid);
    printf("%s %s: the mount grants what the native filesystem grants\n", same ? "PASS" : "FAIL",
           what);
    failures += !same;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout);
    alarm(60);
    CHECK(mkdtemp(folder) && !chmod(folder, 0777));
    atexit(cleanup);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        int quiet = open("/dev/null", O_WRONLY);
        dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-passthrough", "passthrough", "-f", MOUNT, NULL);
        _exit(127);
    }
    char probe[200];
    snprintf(probe, sizeof(probe), MOUNT "%s", folder);
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(probe, &st))
            break;
        CHECK(i < 199);
        nap(50);
    }
    compare("chmod 02755 by an owner outside the file's group", setgid_bit, "setgid", 1, 0);
    compare("chmod 04755 by the owner", setuid_bit, "setuid", 1, USER);
    compare("create with mode 06755", create_special, "create", 0, 0);
    alarm(0);
    return failures ? 1 : 0;
}
