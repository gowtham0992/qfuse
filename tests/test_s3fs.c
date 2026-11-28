/* SPDX-License-Identifier: MIT
 * s3fs-fuse 1.97 on QNX: a bucket of an S3-compatible object store mounted as
 * a directory. The store is the synthetic service of scripts/setup-s3-test.py,
 * which refuses any request whose AWS Signature Version 4 does not verify and keeps a digest of what the
 * bucket holds, so the host can confirm what QNX wrote (run-conformance.sh
 * --s3fs does that after this test).
 *
 * QFUSE_S3_REAL_SERVER=1 runs it against another S3 server on the same
 * address, such as SeaweedFS, and leaves out the last part.
 *
 * The last part is the QNX one. The service never answers a GET for a key
 * containing "stall". With QFUSE_DEADLINE=30:50 a plain read() of such a file
 * at priority 40 returns ETIMEDOUT after about 50 ms, while another object in
 * the same mount is still read.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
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
#define MOUNT "/data/qfuse-s3fs-mnt"
#define S3FS "/data/qfuse/s3fs"
#define SMALL 200037
#define BIG (12 * 1024 * 1024)
static pid_t server;
static int failures;
struct probe {
    int done, result, error;
    int64_t elapsed_ms;
};
static struct probe *probe;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL s3fs line %d: %s errno=%d (%s)\n", __LINE__, #x, errno,          \
                    strerror(errno));                                                              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static void verdict(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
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
/* The same bytes scripts/setup-s3-test.py --verify expects. */
static void pattern(unsigned char *out, size_t n, size_t offset)
{
    for (size_t i = 0; i < n; i++)
        out[i] = (unsigned char)((offset + i) * 31 + 7 + ((offset + i) >> 8));
}
static int put(const char *path, size_t size)
{
    static unsigned char block[65536];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return 0;
    for (size_t done = 0; done < size;) {
        size_t n = size - done < sizeof(block) ? size - done : sizeof(block);
        pattern(block, n, done);
        if (write(fd, block, n) != (ssize_t)n) {
            close(fd);
            return 0;
        }
        done += n;
    }
    return !close(fd);
}
static int holds(const char *path, size_t size)
{
    static unsigned char block[65536], expected[65536];
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) || (size_t)st.st_size != size) {
        if (fd >= 0)
            close(fd);
        return 0;
    }
    size_t done = 0;
    while (done < size) {
        size_t n = size - done < sizeof(block) ? size - done : sizeof(block);
        ssize_t got = read(fd, block, n);
        pattern(expected, n, done);
        if (got != (ssize_t)n || memcmp(block, expected, n))
            break;
        done += n;
    }
    close(fd);
    return done == size;
}
static int mounted(void)
{
    struct stat inside, parent;
    return !stat(MOUNT, &inside) && !stat("/data", &parent) && inside.st_dev != parent.st_dev;
}
/* Starts s3fs in the foreground. Returns 1 once the bucket is mounted. */
static int start(const char *password_file, const char *deadline)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        char option[128];
        int log = open("/data/qfuse-s3fs.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (log >= 0) {
            dup2(log, STDOUT_FILENO);
            dup2(log, STDERR_FILENO);
        }
        if (deadline)
            setenv("QFUSE_DEADLINE", deadline, 1);
        else
            unsetenv("QFUSE_DEADLINE");
        snprintf(option, sizeof(option), "passwd_file=%s", password_file);
        /* Small parts and a small reserve: the guest's data partition is 134 MB. */
        execl(S3FS, "s3fs", "qfuse-test", MOUNT, "-f", "-o", option, "-o",
              "url=http://10.0.2.100:2223", "-o", "use_path_request_style", "-o",
              "ensure_diskfree=16", "-o", "multipart_size=5", "-o", "parallel_count=2", NULL);
        _exit(127);
    }
    for (int i = 0; i < 150; i++) {
        if (mounted())
            return 1;
        if (waitpid(server, NULL, WNOHANG) == server) {
            server = 0;
            return 0;
        }
        nap(100);
    }
    return 0;
}
/* SIGTERM, as qfuse-mount stop sends. Returns the exit status, or -1. */
static int stop(void)
{
    int status = -1;
    if (server <= 0)
        return -1;
    kill(server, SIGTERM);
    for (int i = 0; i < 200; i++) {
        if (waitpid(server, &status, WNOHANG) == server) {
            server = 0;
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        nap(100);
    }
    kill(server, SIGKILL);
    waitpid(server, NULL, 0);
    server = 0;
    return -1;
}
static void cleanup(void)
{
    if (server > 0) {
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
    }
    rmdir(MOUNT);
}
static void timeout_test(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static int listed(const char *directory, const char *name)
{
    DIR *d = opendir(directory);
    struct dirent *e;
    int found = 0;
    while (d && (e = readdir(d)))
        found |= !strcmp(e->d_name, name);
    if (d)
        closedir(d);
    return found;
}
int main(void)
{
    struct stat st;
    char text[64] = {0};
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(600);
    probe = mmap(NULL, sizeof(*probe), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(probe != MAP_FAILED);
    CHECK(!mkdir(MOUNT, 0755) || errno == EEXIST);
    unlink("/data/qfuse-s3fs.log");

    CHECK(start("/data/qfuse/passwd-s3fs", NULL));
    verdict(mounted(), "the bucket is mounted as a QNX path by unmodified s3fs callbacks");
    CHECK(!mkdir(MOUNT "/kept", 0755) && !mkdir(MOUNT "/scratch", 0755));
    verdict(put(MOUNT "/kept/data.bin", SMALL) && holds(MOUNT "/kept/data.bin", SMALL),
            "a 200,037-byte object is written and read back byte for byte");
    int64_t began = now_ms();
    int big = put(MOUNT "/kept/big.bin", BIG) && holds(MOUNT "/kept/big.bin", BIG);
    printf("INFO 12 MiB written as a multipart upload and read back in %lld ms\n",
           (long long)(now_ms() - began));
    verdict(big, "a 12 MiB object is uploaded in parts and read back byte for byte");
    CHECK(put(MOUNT "/scratch/a", 1000));
    verdict(listed(MOUNT, "kept") && listed(MOUNT "/scratch", "a") && !listed(MOUNT "/scratch", "b"),
            "directories list their objects");
    int renamed = !rename(MOUNT "/scratch/a", MOUNT "/kept/moved") &&
                  stat(MOUNT "/scratch/a", &st) && holds(MOUNT "/kept/moved", 1000);
    verdict(renamed, "rename moves an object to another directory");
    int mode = !chmod(MOUNT "/kept/moved", 0600) && !stat(MOUNT "/kept/moved", &st) &&
               (st.st_mode & 0777) == 0600;
    verdict(mode, "chmod is kept in the object's metadata");
    int shorter = !truncate(MOUNT "/kept/moved", 300) && holds(MOUNT "/kept/moved", 300);
    int fd = open(MOUNT "/kept/note", O_WRONLY | O_CREAT | O_APPEND, 0644);
    int appended = fd >= 0 && write(fd, "first ", 6) == 6 && !close(fd) &&
                   (fd = open(MOUNT "/kept/note", O_WRONLY | O_APPEND)) >= 0 &&
                   write(fd, "second", 6) == 6 && !close(fd) &&
                   (fd = open(MOUNT "/kept/note", O_RDONLY)) >= 0 && read(fd, text, 63) == 12 &&
                   !close(fd) && !strcmp(text, "first second");
    verdict(shorter && appended, "truncate shortens an object and O_APPEND extends one");
    int link = !symlink("data.bin", MOUNT "/kept/link") &&
               readlink(MOUNT "/kept/link", text, sizeof(text) - 1) == 8 &&
               holds(MOUNT "/kept/link", SMALL);
    verdict(link, "a symlink is stored and followed");
    CHECK(put(MOUNT "/scratch/gone", 10) && put(MOUNT "/kept/stall-me", 4096) &&
          put(MOUNT "/kept/answers", 4096));
    int removed = !unlink(MOUNT "/scratch/gone") && !rmdir(MOUNT "/scratch") &&
                  stat(MOUNT "/scratch", &st) && errno == ENOENT;
    verdict(removed, "unlink and rmdir remove the object and the directory");
    int status = stop();
    printf("INFO s3fs exit status after SIGTERM: %d\n", status);
    verdict(status == 0 && !mounted(), "s3fs stops cleanly on SIGTERM and the path is released");

    /* A new process has nothing cached: everything comes from the bucket. */
    CHECK(start("/data/qfuse/passwd-s3fs", "30:50"));
    int kept = holds(MOUNT "/kept/data.bin", SMALL) && holds(MOUNT "/kept/moved", 300) &&
               !stat(MOUNT "/kept/moved", &st) && (st.st_mode & 0777) == 0600 &&
               holds(MOUNT "/kept/big.bin", BIG) && stat(MOUNT "/scratch", &st);
    verdict(kept, "after a remount the objects, sizes and modes come back from the bucket");

    /* A real S3 server answers every object, so the deadline part needs the
     * synthetic service; QFUSE_S3_REAL_SERVER=1 leaves it out and says so. */
    if (getenv("QFUSE_S3_REAL_SERVER")) {
        printf("INFO the deadline check is left out: it needs the synthetic service, which "
               "never answers one object\n");
        stop();
        alarm(0);
        return failures ? 1 : 0;
    }
    pid_t reader = fork();
    CHECK(reader >= 0);
    if (!reader) {
        struct sched_param high = {.sched_priority = 40};
        char byte[16];
        int stalled = open(MOUNT "/kept/stall-me", O_RDONLY);
        if (stalled < 0 || sched_setscheduler(0, SCHED_RR, &high))
            _exit(2);
        int64_t start_ms = now_ms();
        errno = 0;
        probe->result = (int)read(stalled, byte, sizeof(byte));
        probe->error = errno;
        probe->elapsed_ms = now_ms() - start_ms;
        probe->done = 1;
        _exit(0);
    }
    nap(1000);
    int other = holds(MOUNT "/kept/answers", 4096);
    if (probe->done)
        printf("INFO priority-40 read() of an object the service does not answer for: returned %d, "
               "errno %d (%s), after %lld ms\n",
               probe->result, probe->error, strerror(probe->error), (long long)probe->elapsed_ms);
    else
        printf("INFO priority-40 read() of an object the service does not answer for: still waiting "
               "after 1000 ms\n");
    verdict(probe->done && probe->result == -1 && probe->error == ETIMEDOUT &&
                probe->elapsed_ms >= 50 && probe->elapsed_ms <= 250,
            "with QFUSE_DEADLINE=30:50 that read() gets ETIMEDOUT between 50 and 250 ms");
    verdict(other, "another object in the same mount is read while that request is stuck");
    kill(reader, SIGKILL);
    waitpid(reader, NULL, 0);
    kill(server, SIGKILL); /* a request is still stuck inside libcurl */
    waitpid(server, NULL, 0);
    server = 0;
    alarm(0);
    return failures ? 1 : 0;
}
