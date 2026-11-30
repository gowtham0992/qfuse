/* SPDX-License-Identifier: MIT
 * Behaviour that Linux FUSE filesystems and their clients rely on, checked
 * against a fixture filesystem that records what it was given (compat_fs.c):
 * one client read or write call is completed in full however large; init is
 * told real transfer sizes; readdir is asked for attributes when the client
 * wants them; a filesystem with mknod and open but no create can create files;
 * a direct_io file that reports size 0 is still read; a directory can be
 * removed right after the file in it was closed and unlinked; creation flags
 * never reach open; rewinddir shows new files; a short reply buffer is
 * respected; hidden names are unpredictable; and what init chose is honoured.
 * Every check runs and reports, so a run on an older library shows which fail.
 */
#include <sys/iomsg.h>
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
static void start(const char *release_ms, int with_create, int small_transfers)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        setenv("QFUSE_COMPAT_RELEASE_MS", release_ms, 1);
        if (with_create)
            setenv("QFUSE_COMPAT_CREATE", "1", 1);
        if (small_transfers)
            setenv("QFUSE_COMPAT_INIT", "1", 1);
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
/* One named value from the fixture's record, as text up to the line end. */
static const char *reported_text(const char *name)
{
    static char text[1200], value[240];
    memset(text, 0, sizeof(text));
    int fd = open(MOUNT "/report", O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && !close(fd));
    char key[64];
    snprintf(key, sizeof(key), "\n%s=", name);
    char *at = strstr(text, key);
    /* A record from an older fixture has fewer lines. */
    if (!at && !strncmp(text, key + 1, strlen(key + 1)))
        at = text - 1;
    if (!at)
        return "";
    snprintf(value, sizeof(value), "%.*s", (int)strcspn(at + strlen(key), "\n"),
             at + strlen(key));
    return value;
}
static long reported(const char *name)
{
    return strtol(reported_text(name), NULL, 10);
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout);
    alarm(180);
    atexit(stop);
    start("0", 0, 0);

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
    if (created) {
        CHECK(write(fd, "abc", 3) == 3 && !close(fd));
        /* Opening the file again with creation and truncation flags: the
         * filesystem's open sees none of them, and is asked to truncate. */
        long before = reported("truncates");
        fd = open(MOUNT "/made", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        struct stat cut;
        int emptied = fd >= 0 && !fstat(fd, &cut) && cut.st_size == 0;
        if (fd >= 0)
            close(fd);
        verdict(emptied && reported("create_flags_at_open") == 0 &&
                    reported("truncates") == before + 1,
                "open flags: O_CREAT, O_EXCL and O_TRUNC never reach the filesystem's open; "
                "truncation is a separate callback");
        /* rewinddir() shows a file created after the first listing. */
        DIR *again_dir = opendir(MOUNT);
        CHECK(again_dir);
        struct dirent *item;
        int early = 0, late = 0;
        while ((item = readdir(again_dir)))
            early |= !strcmp(item->d_name, "later");
        fd = open(MOUNT "/later", O_CREAT | O_EXCL | O_WRONLY, 0644);
        CHECK(fd >= 0 && !close(fd));
        rewinddir(again_dir);
        while ((item = readdir(again_dir)))
            late |= !strcmp(item->d_name, "later");
        closedir(again_dir);
        verdict(!early && late, "rewinddir: a rewound directory shows a file created since it "
                                "was first read");
    } else {
        puts("FAIL open flags: not run, no file could be created");
        puts("FAIL rewinddir: not run, no file could be created");
        failures += 2;
    }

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
    start("0", 1, 0);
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
    /* A client whose reply buffer is smaller than the count in its message
     * gets what fits, and the file position moves by that much only. */
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    io_read_t request;
    memset(&request, 0, sizeof(request));
    request.i.type = _IO_READ;
    request.i.combine_len = sizeof(request.i);
    request.i.nbytes = 131072;
    request.i.xtype = _IO_XTYPE_NONE;
    static char small[4096];
    long fitted = MsgSend(fd, &request.i, sizeof(request.i), small, sizeof(small));
    off_t moved = lseek(fd, 0, SEEK_CUR);
    printf("INFO a read asking for 131072 bytes into a 4096-byte reply buffer returned %ld and "
           "moved the position to %lld\n",
           fitted, (long long)moved);
    verdict(fitted == (long)sizeof(small) && moved == (off_t)sizeof(small) &&
                !memcmp(small, out, sizeof(small)),
            "short reply buffer: the client is told what fitted, not what it asked for");
    CHECK(!ftruncate(fd, BIG) && !close(fd));
    /* A file removed while open is renamed to a hidden name. That name has a
     * random part, so another client cannot occupy it in advance. */
    int held_fd = open(MOUNT "/held", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(held_fd >= 0 && !unlink(MOUNT "/held"));
    char hidden[240], token[64] = "";
    unsigned sequence = 0;
    snprintf(hidden, sizeof(hidden), "%s", reported_text("renamed_to"));
    int random_part = sscanf(hidden, "/.qfuse-hidden.%63[0-9a-f].%u", token, &sequence) == 2 &&
                      strlen(token) == 16;
    printf("INFO a file unlinked while open was renamed to %s\n", hidden);
    verdict(random_part, "hidden names: the name of a file removed while open cannot be "
                         "predicted from the process id");
    CHECK(!close(held_fd));
    fd = open(MOUNT "/big", O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    ssize_t appended = write(fd, out, 100000);
    CHECK(!fstat(fd, &st) && !close(fd));
    verdict(appended == 100000 && st.st_size == BIG + 100000,
            "append: a large appending write lands whole at the end of the file");
    CHECK(!unlink(MOUNT "/big"));
    stop();

    /* A filesystem whose init lowers the transfer sizes and declines
     * attributes with readdir. */
    start("0", 1, 1);
    fd = open(MOUNT "/sized", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(fd >= 0);
    ssize_t sized = write(fd, out, 100000);
    ssize_t sized_back = pread(fd, in, 100000, 0);
    CHECK(!close(fd));
    DIR *plain = opendir(MOUNT);
    CHECK(plain);
    int plain_flags = dircntl(plain, D_GETFLAG);
    CHECK(plain_flags >= 0 && !dircntl(plain, D_SETFLAG, plain_flags | D_FLAG_STAT));
    while (readdir(plain)) {
    }
    closedir(plain);
    long small_w = reported("largest_write"), small_r = reported("largest_read");
    printf("INFO after init asked for 16384: largest write callback %ld, largest read callback "
           "%ld, readdir asked for attributes %ld time(s)\n",
           small_w, small_r, reported("readdir_plus_asked"));
    verdict(sized == 100000 && sized_back == 100000 && !memcmp(in, out, 100000) &&
                small_w == 16384 && small_r == 16384 && reported("readdir_plus_asked") == 0,
            "init choices: a filesystem that lowers max_write and max_read and declines "
            "readdir-plus gets what it asked for");
    stop();

    /* Releases run one at a time and each takes 150 ms here. The file in the
     * directory is closed second, so its release is still queued when the
     * unlink gives up waiting and hides it, and when the rmdir arrives. */
    start("150", 1, 0);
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

    fd = open(MOUNT "/synced", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4);
    long data_before = reported("data_syncs"), full_before = reported("full_syncs");
    int data_ok = !fdatasync(fd);
    long data_after = reported("data_syncs"), full_mid = reported("full_syncs");
    int full_ok = !fsync(fd);
    long full_after = reported("full_syncs");
    CHECK(!close(fd));
    int directory = open(MOUNT, O_RDONLY);
    CHECK(directory >= 0);
    long dir_before = reported("directory_syncs");
    int dir_ok = !fsync(directory);
    long dir_after = reported("directory_syncs");
    CHECK(!close(directory));
    printf("INFO fdatasync: %ld datasync call(s), %ld full; fsync: %ld full; fsync of the root "
           "directory: %ld fsyncdir call(s)\n",
           data_after - data_before, full_mid - full_before, full_after - full_mid,
           dir_after - dir_before);
    verdict(data_ok && full_ok && dir_ok && data_after - data_before == 1 &&
                full_mid == full_before && full_after - full_mid == 1 && dir_after - dir_before == 1,
            "fdatasync reaches fsync with datasync set, fsync without it, and fsync of a "
            "directory reaches fsyncdir, as in libfuse");
    alarm(0);
    return failures ? 1 : 0;
}
