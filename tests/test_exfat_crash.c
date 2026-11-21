/* SPDX-License-Identifier: MIT
 * The exFAT driver is killed while a client is writing, three times in a row,
 * under `qfuse-mount start --restart --check "exfatfsck -p <volume>"`: the
 * volume is checked, and repaired where the tool can, before it is served
 * again. Run twice: with a client that syncs every file, and with one that
 * only writes and closes, as most programs do. Each time, every file that was
 * completed before a kill must read back intact and the volume must pass a
 * read-only check at the end. If a check ever fails the mount must stay down
 * and say why, which fails this test with that information.
 * A last run uses no check and reports what a read-only check finds
 * afterwards, for comparison. A killed process is not a power failure: the
 * system keeps running, so what the driver had written reaches the volume.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNTER "/data/qfuse/qfuse-mount"
#define DRIVER "/data/qfuse/mount.exfat-fuse"
#define MKFS "/data/qfuse/mkexfatfs"
#define FSCK "/data/qfuse/exfatfsck"
#define IMAGE_BYTES (32u * 1024 * 1024)
#define FILE_BYTES (192u * 1024)
#define KILLS 3
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL exfat-crash line %d: %s (%s)\n", __LINE__, #x, strerror(errno)); \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static char folder[] = "/data/qfuse-crash.XXXXXX", image[512], view[512], state[512];
static int mounted, failures;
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
/* Runs a program; returns its exit code and optionally its output. */
static int run(char *const args[], char *out, size_t size)
{
    int fds[2];
    CHECK(!pipe(fds));
    pid_t p = fork();
    CHECK(p >= 0);
    if (!p) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        execv(args[0], args);
        _exit(127);
    }
    close(fds[1]);
    size_t used = 0;
    char sink[512];
    for (;;) {
        int keep = out && used + 1 < size;
        ssize_t n = read(fds[0], keep ? out + used : sink, keep ? size - 1 - used : sizeof(sink));
        if (n <= 0)
            break;
        if (keep)
            used += (size_t)n;
    }
    if (out)
        out[used] = 0;
    close(fds[0]);
    int status;
    CHECK(waitpid(p, &status, 0) == p);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
static void format(void)
{
    unlink(image);
    int fd = open(image, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, IMAGE_BYTES) == 0 && close(fd) == 0);
    char *mkfs[] = {MKFS, "-n", "CRASH", image, NULL};
    CHECK(run(mkfs, NULL, 0) == 0);
}
static void start(int with_check)
{
    char check[700];
    snprintf(check, sizeof(check), FSCK " -p %s", image);
    char *args[16];
    int n = 0;
    args[n++] = MOUNTER;
    args[n++] = "start";
    args[n++] = "--restart";
    if (with_check) {
        args[n++] = "--check";
        args[n++] = check;
    }
    args[n++] = view;
    args[n++] = "--";
    args[n++] = DRIVER;
    args[n++] = image;
    args[n++] = view;
    args[n] = NULL;
    CHECK(run(args, NULL, 0) == 0);
    mounted = 1;
}
static void stop_cleanly(void)
{
    char *args[] = {MOUNTER, "stop", view, NULL};
    int result = 1;
    for (int i = 0; result && i < 40; i++) {
        result = run(args, NULL, 0);
        if (result)
            nap(250);
    }
    CHECK(result == 0);
    mounted = 0;
}
static void cleanup(void)
{
    if (mounted) {
        char *args[] = {MOUNTER, "stop", "--force", view, NULL};
        (void)run(args, NULL, 0);
    }
    char command[1200];
    snprintf(command, sizeof(command), "rm -rf %s %s", state, view);
    if (system(command)) {
    }
    if (getenv("QFUSE_EXFAT_KEEP"))
        printf("INFO kept %s\n", image);
    else
        unlink(image);
    rmdir(folder);
}
/* The driver's process and how often it has been restarted, from `status`. */
static int serving(pid_t *pid, unsigned *restarts)
{
    char text[1024];
    char *args[] = {MOUNTER, "status", view, NULL};
    if (run(args, text, sizeof(text)))
        return 0;
    const char *p = strstr(text, "(pid ");
    const char *r = strstr(text, "restarted ");
    if (!p || !r)
        return 0;
    *pid = (pid_t)atol(p + 5);
    *restarts = (unsigned)atol(r + 10);
    return 1;
}
static unsigned char pattern(unsigned file, size_t i)
{
    return (unsigned char)(((i + file * 977u) * 2654435761u) >> 13);
}
static void name_of(char out[600], unsigned file)
{
    snprintf(out, 600, "%s/file-%03u.bin", view, file);
}
/* Writes numbered files until a write fails. Each file that was completely
 * written, synced if asked, and closed is reported to the parent as its number. While
 * the driver is down the path names the empty directory underneath, so a file
 * that did not open on the volume is removed and ends the writer. */
static void writer(unsigned first, int report, dev_t volume, int sync_each)
{
    static unsigned char data[FILE_BYTES];
    for (unsigned file = first;; file++) {
        char path[600];
        name_of(path, file);
        for (size_t i = 0; i < FILE_BYTES; i++)
            data[i] = pattern(file, i);
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        struct stat st;
        if (fd < 0)
            _exit(0);
        if (fstat(fd, &st) || st.st_dev != volume) {
            unlink(path);
            _exit(0);
        }
        for (size_t done = 0; done < FILE_BYTES; done += 8192)
            if (write(fd, data + done, 8192) != 8192)
                _exit(0);
        if ((sync_each && fsync(fd)) || close(fd))
            _exit(0);
        if (write(report, &file, sizeof(file)) != (ssize_t)sizeof(file))
            _exit(0);
    }
}
static int intact(unsigned file)
{
    static unsigned char back[FILE_BYTES];
    char path[600];
    name_of(path, file);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    size_t got = 0;
    ssize_t n;
    while (got < FILE_BYTES && (n = read(fd, back + got, FILE_BYTES - got)) > 0)
        got += (size_t)n;
    close(fd);
    if (got != FILE_BYTES)
        return 0;
    for (size_t i = 0; i < FILE_BYTES; i++)
        if (back[i] != pattern(file, i))
            return 0;
    return 1;
}
/* Has the supervisor left the mount down because its check failed? */
static int held_down(void)
{
    char text[1024];
    char *args[] = {MOUNTER, "status", view, NULL};
    return run(args, text, sizeof(text)) == 3 && strstr(text, "check before restart failed");
}
static long long cut[KILLS]; /* size of the file that was being written, -1 if absent */
/* Kills the driver mid-write `kills` times. Returns how many kills were
 * recovered; *kept counts completed files, *lost those that did not read back.
 * *held is set if the mount was left down by a failed check instead. */
static unsigned kill_cycles(unsigned kills, int sync_each, unsigned *kept, unsigned *lost,
                            uint64_t *slowest_ms, int *held)
{
    unsigned next = 0, recovered = 0;
    *kept = *lost = 0;
    *slowest_ms = 0;
    *held = 0;
    for (unsigned cycle = 1; cycle <= kills; cycle++) {
        int fds[2];
        struct stat mount_point;
        CHECK(!pipe(fds) && !stat(view, &mount_point));
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(fds[0]);
            writer(next, fds[1], mount_point.st_dev, sync_each);
        }
        close(fds[1]);
        unsigned file, done = 0;
        while (done < 2 && read(fds[0], &file, sizeof(file)) == (ssize_t)sizeof(file))
            done++;
        CHECK(done == 2);
        nap(15); /* the writer is now inside its next file */
        pid_t driver = 0;
        unsigned restarts = 0;
        CHECK(serving(&driver, &restarts) && driver > 1 && !kill(driver, SIGKILL));
        uint64_t began = now();
        nap(100);
        kill(child, SIGKILL); /* normally gone already: its descriptor died */
        /* Files completed between the count above and the kill count too. */
        while (read(fds[0], &file, sizeof(file)) == (ssize_t)sizeof(file))
            done++;
        close(fds[0]);
        CHECK(waitpid(child, NULL, 0) == child);
        int back = 0;
        for (int i = 0; !back && !*held && i < 600; i++) {
            pid_t current = 0;
            back = serving(&current, &restarts) && current != driver && restarts == cycle;
            if (!back && !(*held = held_down()))
                nap(50);
        }
        if (!back)
            return recovered;
        uint64_t took = (now() - began) / 1000000;
        if (took > *slowest_ms)
            *slowest_ms = took;
        recovered++;
        for (unsigned f = next; f < next + done; f++)
            *lost += !intact(f);
        *kept += done;
        char partial[600];
        struct stat torn;
        name_of(partial, next + done);
        if (cycle <= KILLS)
            cut[cycle - 1] = stat(partial, &torn) ? -1 : (long long)torn.st_size;
        /* The file that was being written may exist in part; start after it. */
        next += done + 1;
    }
    return recovered;
}
static void show_check_output(void)
{
    char command[900];
    snprintf(command, sizeof(command),
             "for f in %s/*.check; do test -f \"$f\" && grep -E 'ERRORS|No errors' \"$f\" | "
             "sed 's/^/INFO last check before restart: /'; done",
             state);
    fflush(stdout);
    if (system(command)) {
    }
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    alarm(420);
    CHECK(mkdtemp(folder));
    atexit(cleanup);
    snprintf(image, sizeof(image), "%s/volume.img", folder);
    snprintf(view, sizeof(view), "%s/view", folder);
    snprintf(state, sizeof(state), "%s/run", folder);
    CHECK(!mkdir(view, 0700) && !mkdir(state, 0700) && !setenv("QFUSE_STATE_DIR", state, 1));
    char report[4096];
    char *verify[] = {FSCK, "-n", image, NULL};

    unsigned kept, lost, recovered;
    uint64_t slowest;
    int held;

    for (int syncing = 1; syncing >= 0; syncing--) {
        const char *who = syncing ? "synced files" : "files only closed";
        format();
        start(1);
        recovered = kill_cycles(KILLS, syncing, &kept, &lost, &slowest, &held);
        show_check_output();
        int usable = 0;
        if (recovered == KILLS) {
            char path[600];
            snprintf(path, sizeof(path), "%s/after.txt", view);
            int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
            usable = fd >= 0 && write(fd, "still writable\n", 15) == 15 && !close(fd);
            stop_cleanly();
        } else if (held) {
            puts("INFO the check before a restart failed and the mount was left down");
            char *clear[] = {MOUNTER, "stop", view, NULL};
            (void)run(clear, NULL, 0);
            mounted = 0;
        }
        int clean = recovered == KILLS && run(verify, report, sizeof(report)) == 0;
        if (recovered == KILLS && !clean)
            fprintf(stderr, "%s\n", report);
        printf("INFO %s: %u of %u kills recovered, slowest %llu ms including the check; %u "
               "files completed, %u not intact; the file being written at each kill was left at "
               "%lld, %lld and %lld of %u bytes (-1: no entry)\n",
               who, recovered, KILLS, (unsigned long long)slowest, kept, lost, cut[0], cut[1],
               cut[2], FILE_BYTES);
        verdict(recovered == KILLS && kept >= 2 * KILLS && !lost && usable && clean,
                syncing ? "exFAT killed mid-write three times: checked and served again each "
                          "time, every synced file intact, volume passes its check afterwards"
                        : "the same with a client that only writes and closes: every closed "
                          "file intact, volume passes its check afterwards");
    }

    /* For comparison only: files only closed and no check before the restart. */
    format();
    start(0);
    recovered = kill_cycles(KILLS, 0, &kept, &lost, &slowest, &held);
    if (recovered == KILLS)
        stop_cleanly();
    int code = run(verify, report, sizeof(report));
    const char *summary = strstr(report, "ERRORS FOUND");
    printf("INFO no check, files only closed: %u of %u kills recovered; %u files completed, %u "
           "not intact; read-only check afterwards: %s",
           recovered, KILLS, kept, lost, code == 0 ? "no errors\n" : summary ? summary : "failed\n");
    alarm(0);
    return failures ? 1 : 0;
}
