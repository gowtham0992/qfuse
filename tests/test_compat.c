/* SPDX-License-Identifier: MIT
 * Behaviour that Linux FUSE filesystems and their clients rely on, checked
 * against a fixture filesystem that records what it was given (compat_fs.c):
 * one client read or write call is completed in full however large; init is
 * told real transfer sizes; readdir is asked for attributes when the client
 * wants them; a filesystem with mknod and open but no create can create files;
 * a direct_io file that reports size 0 is still read; and a directory can be
 * removed right after the file in it was closed and unlinked.
 * Every check runs and reports, so a run on an older library shows which fail.
 */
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
#define MOUNT "/qfuse-compat"
#define BIG 300000
static pid_t server;
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL compat line %d: %s errno=%d\n", __LINE__, #x, errno);            \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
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
static void timeout(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static void start(const char *release_ms, int with_create)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        setenv("QFUSE_COMPAT_RELEASE_MS", release_ms, 1);
        if (with_create)
            setenv("QFUSE_COMPAT_CREATE", "1", 1);
        int quiet = open("/dev/null", O_WRONLY);
        dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-compat", "compat-fs", "-f", MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(MOUNT "/report", &st))
            return;
        nap(50);
    }
    CHECK(!"fixture filesystem did not start");
}
/* One named number from the fixture's record. */
static long reported(const char *name)
{
    char text[600] = {0};
    int fd = open(MOUNT "/report", O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && !close(fd));
    char key[64];
    snprintf(key, sizeof(key), "%s=", name);
    char *at = strstr(text, key);
    CHECK(at);
    return strtol(at + strlen(key), NULL, 10);
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout);
    alarm(120);
    atexit(stop);
    start("0", 0);

    long major = reported("proto_major"), max_write = reported("max_write"),
         max_read = reported("max_read");
    printf("INFO init was told protocol %ld.%ld, max_write %ld, max_read %ld\n", major,
           reported("proto_minor"), max_write, max_read);
    verdict(major == 7 && max_write > 0 && max_read > 0,
            "init: the filesystem is told a protocol revision and real transfer sizes");

    /* The fixture has no create callback. */
    int fd = open(MOUNT "/made", O_CREAT | O_EXCL | O_RDWR, 0644);
    int created = fd >= 0;
    int again = open(MOUNT "/made", O_CREAT | O_EXCL | O_RDWR, 0644);
    int exclusive = again < 0 && errno == EEXIST;
    if (again >= 0)
        close(again);
    verdict(created && exclusive && reported("mknods") == 1 &&
                reported("create_flags_at_open") == 0,
            "create: a filesystem with mknod and open but no create can create files");
    if (created)
        CHECK(!close(fd));

    DIR *d = opendir(MOUNT);
    CHECK(d);
    int flags = dircntl(d, D_GETFLAG);
    CHECK(flags >= 0 && !dircntl(d, D_SETFLAG, flags | D_FLAG_STAT));
    struct dirent *e;
    int with_stat = 0;
    while ((e = readdir(d)))
        if (!strcmp(e->d_name, "made"))
            for (struct dirent_extra *x = _DEXTRA_FIRST(e); _DEXTRA_VALID(x, e);
                 x = _DEXTRA_NEXT(x))
                with_stat |= x->d_type == _DTYPE_LSTAT;
    closedir(d);
    verdict(reported("readdir_plus_asked") > 0 && (with_stat || !created),
            "readdir: a client that wants attributes makes QFuse ask the filesystem for them");

    fd = open(MOUNT "/generated", O_RDONLY);
    CHECK(fd >= 0);
    struct stat st;
    CHECK(!fstat(fd, &st));
    char text[2048];
    ssize_t total = 0, n;
    while ((n = read(fd, text + total, sizeof(text) - (size_t)total)) > 0)
        total += n;
    CHECK(!close(fd));
    verdict(st.st_size == 0 && total == 1000 && text[0] == 'a' && text[999] == 'a' + 999 % 26,
            "direct_io: a file that reports size 0 is read to the end of its content");
    stop();

    /* The remaining checks are not about the mknod fallback, so the fixture
     * offers create and they also run against a library without the fallback. */
    start("0", 1);
    fd = open(MOUNT "/big", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(fd >= 0);
    static char out[BIG], in[BIG];
    for (int i = 0; i < BIG; i++)
        out[i] = (char)(i * 7 + i / 251);
    ssize_t wrote = write(fd, out, BIG);
    ssize_t got = pread(fd, in, BIG, 0);
    int same = got == BIG && !memcmp(in, out, BIG);
    /* A read that reaches the end of the file returns what is there. */
    ssize_t tail = pread(fd, in, BIG, 200000);
    ssize_t part = pwrite(fd, out, 150000, 100000);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    ssize_t sequential = read(fd, in, 250000);
    off_t position = lseek(fd, 0, SEEK_CUR);
    long piece_w = reported("largest_write"), piece_r = reported("largest_read");
    max_write = reported("max_write");
    max_read = reported("max_read");
    printf("INFO one write of %d returned %zd, one read of %d returned %zd; largest callback: "
           "write %ld, read %ld\n",
           BIG, wrote, BIG, got, piece_w, piece_r);
    verdict(wrote == BIG && same && tail == 100000 && part == 150000 && sequential == 250000 &&
                position == 250000 && max_write > 0 && piece_w <= max_write && max_read > 0 &&
                piece_r <= max_read,
            "large transfers: one read or write call is completed in full, in callbacks no "
            "larger than the filesystem was told");
    CHECK(!ftruncate(fd, BIG) && !close(fd));
    fd = open(MOUNT "/big", O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    ssize_t appended = write(fd, out, 100000);
    CHECK(!fstat(fd, &st) && !close(fd));
    verdict(appended == 100000 && st.st_size == BIG + 100000,
            "append: a large appending write lands whole at the end of the file");
    CHECK(!unlink(MOUNT "/big"));
    stop();

    /* Releases run one at a time and each takes 150 ms here. The file in the
     * directory is closed second, so its release is still queued when the
     * unlink gives up waiting and hides it, and when the rmdir arrives. */
    start("150", 1);
    CHECK(!mkdir(MOUNT "/dir", 0755));
    int other = open(MOUNT "/other", O_CREAT | O_EXCL | O_WRONLY, 0644);
    fd = open(MOUNT "/dir/file", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(other >= 0 && fd >= 0 && write(fd, "data", 4) == 4);
    CHECK(!close(other) && !close(fd));
    int gone = !unlink(MOUNT "/dir/file");
    int removed = !rmdir(MOUNT "/dir");
    int error = errno;
    if (!removed)
        printf("INFO rmdir right after close and unlink failed with errno %d\n", error);
    verdict(gone && removed, "rmdir: a directory can be removed right after the file in it was "
                             "closed and unlinked, with its release still queued");
    alarm(0);
    return failures ? 1 : 0;
}
