/* SPDX-License-Identifier: MIT
 * Native checks for the optional exFAT port: an exFAT volume in an image file
 * is formatted on the target, mounted through QFuse, written, remounted and
 * read back. With an argument, mounts that existing image read-only and lists
 * it instead (used for a volume formatted on another operating system).
 */
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define MOUNTER "/data/qfuse/qfuse-mount"
#define DRIVER "/data/qfuse/mount.exfat-fuse"
#define MKFS "/data/qfuse/mkexfatfs"
#define IMAGE_BYTES (32u * 1024 * 1024)
#define PAYLOAD_BYTES (300u * 1024 + 17)
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL exfat line %d: %s (%s)\n", __LINE__, #x, strerror(errno));       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static char folder[] = "/data/qfuse-exfat.XXXXXX", image[512], view[512];
static int mounted, own_image;
static int command(char *const args[])
{
    pid_t p = fork();
    CHECK(p >= 0);
    if (!p) {
        int quiet = open("/dev/null", O_WRONLY);
        dup2(quiet, STDOUT_FILENO);
        execv(args[0], args);
        _exit(127);
    }
    int status;
    CHECK(waitpid(p, &status, 0) == p);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
static void start(const char *volume, int read_only)
{
    char *rw[] = {MOUNTER, "start", view, "--", DRIVER, (char *)volume, view, NULL};
    char *ro[] = {MOUNTER, "start", view, "--", DRIVER, "-o", "ro", (char *)volume, view, NULL};
    CHECK(command(read_only ? ro : rw) == 0);
    mounted = 1;
}
/* A graceful stop lets the driver write its allocation bitmap and directory entries. */
static void stop_cleanly(void)
{
    char *args[] = {MOUNTER, "stop", view, NULL};
    int result = 1;
    for (int i = 0; result && i < 20; i++) {
        result = command(args);
        if (result)
            usleep(250000);
    }
    CHECK(result == 0);
    mounted = 0;
}
static void cleanup(void)
{
    if (mounted) {
        char *args[] = {MOUNTER, "stop", "--force", view, NULL};
        (void)command(args);
    }
    if (own_image && getenv("QFUSE_EXFAT_KEEP"))
        printf("INFO kept %s\n", image);
    else if (own_image)
        unlink(image);
    rmdir(view);
    rmdir(folder);
}
static unsigned char pattern(size_t i)
{
    return (unsigned char)((i * 2654435761u) >> 13);
}
static void path(char out[600], const char *name)
{
    snprintf(out, 600, "%s/%s", view, name);
}
static int listed(const char *directory, const char *name)
{
    DIR *d = opendir(directory);
    CHECK(d);
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)))
        found |= !strcmp(e->d_name, name);
    closedir(d);
    return found;
}
static void verify_payload(const char *file)
{
    static unsigned char back[PAYLOAD_BYTES + 1];
    int fd = open(file, O_RDONLY);
    CHECK(fd >= 0);
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd, back + got, sizeof(back) - got);
        CHECK(n >= 0);
        if (!n)
            break;
        got += (size_t)n;
    }
    CHECK(close(fd) == 0 && got == PAYLOAD_BYTES);
    for (size_t i = 0; i < got; i++)
        CHECK(back[i] == pattern(i));
}
static int foreign(const char *volume)
{
    start(volume, 1);
    DIR *d = opendir(view);
    CHECK(d);
    struct dirent *e;
    unsigned entries = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char file[600], text[200] = {0};
        struct stat st;
        path(file, e->d_name);
        CHECK(stat(file, &st) == 0);
        printf("INFO %s  %lld bytes\n", e->d_name, (long long)st.st_size);
        if (S_ISREG(st.st_mode)) {
            int fd = open(file, O_RDONLY);
            CHECK(fd >= 0);
            ssize_t n = read(fd, text, sizeof(text) - 1);
            CHECK(n >= 0 && close(fd) == 0);
            text[strcspn(text, "\r\n")] = 0;
            printf("INFO   first line: %s\n", text);
        }
        entries++;
    }
    closedir(d);
    char refused[600];
    path(refused, "written-on-qnx");
    errno = 0;
    int fd = open(refused, O_CREAT | O_WRONLY, 0644);
    CHECK(fd < 0 && errno == EROFS);
    stop_cleanly();
    CHECK(entries > 0);
    puts("PASS exFAT volume formatted elsewhere: mounted read-only, listed and read; writes refused");
    return 0;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(mkdtemp(folder));
    snprintf(image, sizeof(image), "%s/volume.img", folder);
    snprintf(view, sizeof(view), "%s/mnt", folder);
    CHECK(mkdir(view, 0700) == 0);
    atexit(cleanup);
    if (argc > 1)
        return foreign(argv[1]);

    own_image = 1;
    int fd = open(image, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, IMAGE_BYTES) == 0 && close(fd) == 0);
    char *format[] = {MKFS, "-n", "QFUSE", image, NULL};
    CHECK(command(format) == 0);

    start(image, 0);
    struct statvfs space;
    CHECK(statvfs(view, &space) == 0);
    unsigned long long total = (unsigned long long)space.f_blocks * space.f_frsize;
    CHECK(total > IMAGE_BYTES / 2 && total <= IMAGE_BYTES);

    char directory[600], file[600], renamed[600], upper[600], unicode[600];
    path(directory, "Photos");
    path(file, "Photos/first.bin");
    path(renamed, "Photos/Second Name.bin");
    path(upper, "PHOTOS/SECOND NAME.BIN");
    path(unicode, "Photos/gr\xc3\xbc\xc3\x9f" "e \xe6\x97\xa5\xe6\x9c\xac.txt"); /* grüße 日本.txt */
    CHECK(mkdir(directory, 0755) == 0);
    fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0);
    static unsigned char payload[PAYLOAD_BYTES];
    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = pattern(i);
    for (size_t sent = 0; sent < sizeof(payload);) {
        ssize_t n = write(fd, payload + sent, sizeof(payload) - sent);
        CHECK(n > 0);
        sent += (size_t)n;
    }
    CHECK(close(fd) == 0);
    verify_payload(file);
    CHECK(rename(file, renamed) == 0 && access(file, F_OK) < 0 && errno == ENOENT);
    fd = open(unicode, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "exFAT on QNX\n", 13) == 13 && close(fd) == 0);
    CHECK(truncate(unicode, 5) == 0);
    struct stat st;
    CHECK(stat(unicode, &st) == 0 && st.st_size == 5);
    /* exFAT names are case-insensitive and case-preserving. */
    CHECK(stat(upper, &st) == 0 && st.st_size == PAYLOAD_BYTES);
    CHECK(listed(directory, "Second Name.bin") && !listed(directory, "SECOND NAME.BIN"));
    /* The driver is not thread-safe and asks for -s: four clients at once must
     * still each get their own bytes back, with callbacks serialized. */
    pid_t writers[4];
    for (int w = 0; w < 4; w++) {
        writers[w] = fork();
        CHECK(writers[w] >= 0);
        if (!writers[w]) {
            char name[64], mine[600];
            static unsigned char block[70000], back[70000];
            for (int round = 0; round < 6; round++) {
                snprintf(name, sizeof(name), "Photos/client-%d-%d.bin", w, round);
                path(mine, name);
                for (size_t i = 0; i < sizeof(block); i++)
                    block[i] = pattern(i + (size_t)(w * 131 + round));
                const char *step = "create";
                int out = open(mine, O_CREAT | O_EXCL | O_RDWR, 0644);
                int ok = out >= 0;
                /* Portable clients loop; QFuse itself completes a transfer in one call. */
                for (size_t at = 0; ok && at < sizeof(block);) {
                    ssize_t n = write(out, block + at, sizeof(block) - at);
                    step = "write", ok = n > 0;
                    at += ok ? (size_t)n : 0;
                }
                for (size_t at = 0; ok && at < sizeof(back);) {
                    ssize_t n = pread(out, back + at, sizeof(back) - at, (off_t)at);
                    step = "read", ok = n > 0;
                    at += ok ? (size_t)n : 0;
                }
                if (ok)
                    step = "compare", errno = 0, ok = !memcmp(block, back, sizeof(block));
                if (ok)
                    step = "close", ok = !close(out);
                if (ok && round % 2)
                    step = "unlink", ok = !unlink(mine);
                if (!ok) {
                    fprintf(stderr, "client %d round %d: %s failed (%s)\n", w, round, step,
                            strerror(errno));
                    _exit(1);
                }
            }
            _exit(0);
        }
    }
    for (int w = 0; w < 4; w++) {
        int status;
        CHECK(waitpid(writers[w], &status, 0) == writers[w]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    stop_cleanly();

    /* Everything must come back from the image, through a new driver process. */
    start(image, 0);
    verify_payload(renamed);
    CHECK(listed(directory, "gr\xc3\xbc\xc3\x9f" "e \xe6\x97\xa5\xe6\x9c\xac.txt"));
    CHECK(stat(unicode, &st) == 0 && st.st_size == 5);
    for (int w = 0; w < 4; w++)
        for (int round = 0; round < 6; round++) {
            char name[64], kept[600];
            snprintf(name, sizeof(name), "Photos/client-%d-%d.bin", w, round);
            path(kept, name);
            if (round % 2) {
                CHECK(access(kept, F_OK) < 0 && errno == ENOENT);
                continue;
            }
            CHECK(stat(kept, &st) == 0 && st.st_size == 70000);
            int in = open(kept, O_RDONLY);
            static unsigned char back[70000];
            CHECK(in >= 0);
            for (size_t at = 0; at < sizeof(back);) {
                ssize_t n = read(in, back + at, sizeof(back) - at);
                CHECK(n > 0);
                at += (size_t)n;
            }
            CHECK(!close(in));
            for (size_t i = 0; i < sizeof(back); i++)
                CHECK(back[i] == pattern(i + (size_t)(w * 131 + round)));
            CHECK(unlink(kept) == 0);
        }
    CHECK(unlink(renamed) == 0 && unlink(unicode) == 0 && rmdir(directory) == 0);
    CHECK(!listed(view, "Photos"));
    stop_cleanly();

    start(image, 1);
    errno = 0;
    CHECK(mkdir(directory, 0755) < 0 && errno == EROFS);
    stop_cleanly();
    puts("PASS native exFAT: format, mount, write/read across clusters, rename, Unicode and "
         "case-insensitive names, truncate, four concurrent clients, persistence across remount, "
         "removal, read-only mount");
    return 0;
}
