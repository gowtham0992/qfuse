/* SPDX-License-Identifier: MIT
 * exFAT kill campaign: the exFAT driver is killed with SIGKILL at a random
 * moment, many times over, while a client runs a random mix of file
 * operations on its volume.
 *
 * Each round:
 *   1. the volume is mounted with qfuse-mount;
 *   2. a client process makes, writes, closes (syncing about half of the
 *      files), truncates, renames and removes files and directories, chosen by
 *      a generator seeded from the round number, and reports each operation as
 *      it starts and as it completes;
 *   3. after a random number of completed operations and a random further
 *      delay, the driver is killed;
 *   4. exfatfsck -n records whether the volume needs repair, exfatfsck -p
 *      repairs it, and a second exfatfsck -n must then find no errors;
 *   5. the volume is mounted again and every operation that had completed must
 *      be there: each file with its exact size and bytes, each directory, and
 *      nothing that was removed. The one operation in progress at the kill may
 *      have happened or not, and is resolved from what is found.
 *
 * A killed process is not a power failure: the system keeps running, so what
 * the driver had handed to the volume file reaches it. This tests the driver
 * and QFuse under abrupt process death, not the medium.
 *
 *   test-exfat-campaign [--kills N] [--seed S] [--corrupt]
 *
 * QFUSE_EXFAT_DRIVER names another driver binary to test.
 *
 * --corrupt is the control: after the first kill it changes one byte of a
 * completed file inside the volume image, behind the driver's back. The
 * campaign must then report a difference or an unrepairable volume; the test
 * passes only if it does.
 *
 * The supervisor's own restart (qfuse-mount start --restart --check) gives up
 * after more than five crashes in a minute, by design, so this campaign does
 * the check and the restart itself; test-exfat-crash covers the supervisor.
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
#define MOUNTER "/data/qfuse/qfuse-mount"
#define MKFS "/data/qfuse/mkexfatfs"
#define FSCK "/data/qfuse/exfatfsck"
#define IMAGE_BYTES (24u * 1024 * 1024)
#define SPACE_LIMIT (12u * 1024 * 1024)
#define ENTRIES 160
#define DIRS 6
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL exfat-campaign line %d: %s (%s)\n", __LINE__, #x,                \
                    strerror(errno));                                                              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
enum kind { CREATE, UNLINK, RENAME, TRUNCATE, MKDIR, RMDIR };
static const char *const kind_name[] = {"create", "unlink", "rename", "truncate", "mkdir", "rmdir"};
struct entry {
    int live, directory;
    char path[128];
    uint32_t size, seed;
};
struct op {
    int phase; /* 0 begins, 1 completed */
    int kind, sync;
    int slot, slot2;
    char path[128], path2[128];
    uint32_t size, seed;
};
static struct entry model[ENTRIES];
static char folder[] = "/data/qfuse-campaign.XXXXXX", image[256], view[256], state[256];
static int mounted, trace;
static uint64_t rng;
static unsigned long long stat_kills, stat_dirty, stat_repaired, stat_ops, stat_synced,
    stat_inflight[6], stat_inflight_done[6], stat_torn_create, stat_odd_truncate;
static unsigned long long recover_ms_max, recover_ms_total, stat_stuck_clients;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 11);
}
static uint32_t below(uint32_t n)
{
    return rnd() % n;
}
static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static unsigned char pattern(uint32_t seed, uint32_t i)
{
    return (unsigned char)(((i + seed * 977u) * 2654435761u) >> 13);
}
/* Runs a program; returns its exit code and, if asked, its output. */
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
static void full(char *out, size_t size, const char *relative)
{
    snprintf(out, size, "%s/%s", view, relative);
}
static int on_volume(void)
{
    struct stat a, b;
    return !stat(view, &a) && !stat(folder, &b) && a.st_dev != b.st_dev;
}
/* The path is the plain directory again (not the volume, and not a mount
 * entry the kernel has yet to remove, which answers ESRCH). */
static int unmounted(void)
{
    struct stat a, b;
    return !stat(view, &a) && !stat(folder, &b) && a.st_dev == b.st_dev;
}
static void start(void)
{
    char *clear[] = {MOUNTER, "stop", "--force", view, NULL};
    char said[512];
    int cleared = run(clear, said, sizeof(said)); /* a record left by the killed driver */
    if (trace)
        fprintf(stderr, "TRACE stop --force before start: exit %d: %s", cleared, said);
    const char *driver = getenv("QFUSE_EXFAT_DRIVER");
    char *args[] = {MOUNTER, "start", view, "--",
                    (char *)(driver ? driver : "/data/qfuse/mount.exfat-fuse"), image, view, NULL};
    char out[1024];
    int code = run(args, out, sizeof(out));
    if (code)
        fprintf(stderr, "%s", out);
    CHECK(code == 0 && on_volume());
    mounted = 1;
}
/* The driver's process, from `status`, confirmed by the kernel's record of
 * the program it runs, so that nothing else is ever killed. */
static pid_t driver_pid(void)
{
    for (int attempt = 0; attempt < 40; attempt++) {
        char text[1024], proc[64], exe[512] = "";
        char *args[] = {MOUNTER, "status", view, NULL};
        int code = run(args, text, sizeof(text));
        const char *p = code ? NULL : strstr(text, "(pid ");
        pid_t pid = p ? (pid_t)atol(p + 5) : 0;
        if (pid > 1) {
            snprintf(proc, sizeof(proc), "/proc/%d/exefile", (int)pid);
            int fd = open(proc, O_RDONLY);
            ssize_t n = fd >= 0 ? read(fd, exe, sizeof(exe) - 1) : -1;
            if (fd >= 0)
                close(fd);
            exe[n > 0 ? n : 0] = 0;
            if (strstr(exe, "mount.exfat-fuse"))
                return pid;
        }
        if (trace)
            fprintf(stderr, "TRACE status exit %d, pid %d, program \"%s\": not the driver yet\n", code,
                    (int)pid, exe);
        nap(50);
    }
    return 0;
}
static void cleanup(void)
{
    if (mounted) {
        char *args[] = {MOUNTER, "stop", "--force", view, NULL};
        (void)run(args, NULL, 0);
    }
    char command[900];
    snprintf(command, sizeof(command), "rm -rf %s %s", state, view);
    if (system(command)) {
    }
    unlink(image);
    rmdir(folder);
}
static int find_free(void)
{
    for (int i = 0; i < ENTRIES; i++)
        if (!model[i].live)
            return i;
    return -1;
}
static int pick_live(int directory, int empty_only)
{
    int candidates[ENTRIES], n = 0;
    for (int i = 0; i < ENTRIES; i++) {
        if (!model[i].live || model[i].directory != directory)
            continue;
        if (empty_only) {
            size_t len = strlen(model[i].path);
            int has = 0;
            for (int j = 0; j < ENTRIES; j++)
                has |= model[j].live && j != i && !strncmp(model[j].path, model[i].path, len) &&
                       model[j].path[len] == '/';
            if (has)
                continue;
        }
        candidates[n++] = i;
    }
    return n ? candidates[below((uint32_t)n)] : -1;
}
static uint64_t used_space(void)
{
    uint64_t total = 0;
    for (int i = 0; i < ENTRIES; i++)
        if (model[i].live && !model[i].directory)
            total += model[i].size;
    return total;
}
static int path_taken(const char *path)
{
    for (int i = 0; i < ENTRIES; i++)
        if (model[i].live && !strcmp(model[i].path, path))
            return 1;
    return 0;
}
/* A new name, in the root or in a live directory. */
static void new_name(char *out, size_t size, int directory)
{
    for (;;) {
        int parent = below(3) ? pick_live(1, 0) : -1;
        unsigned n = below(1000);
        if (parent >= 0)
            snprintf(out, size, "%s/%s%03u", model[parent].path, directory ? "d" : "f", n);
        else
            snprintf(out, size, "%s%03u", directory ? "d" : "f", n);
        if (!path_taken(out) && strlen(out) < 40)
            return;
    }
}
/* Chooses the next operation from the model. Returns 0 if none fits. */
static int choose(struct op *o)
{
    memset(o, 0, sizeof(*o));
    uint32_t r = below(100);
    int free_slot = find_free(), dirs = 0;
    for (int i = 0; i < ENTRIES; i++)
        dirs += model[i].live && model[i].directory;
    if (used_space() > SPACE_LIMIT)
        r = 40; /* make room */
    if (r < 40 && free_slot >= 0) {
        o->kind = CREATE;
        o->slot = free_slot;
        new_name(o->path, sizeof(o->path), 0);
        uint32_t s = below(100);
        o->size = s < 20 ? below(4096) : s < 85 ? 4096 + below(120000) : 131072 + below(400000);
        o->seed = rnd();
        o->sync = below(2);
    } else if (r < 60) {
        o->kind = UNLINK;
        o->slot = pick_live(0, 0);
    } else if (r < 75) {
        o->kind = RENAME;
        o->slot = pick_live(below(5) == 0, 0);
        if (o->slot >= 0) {
            new_name(o->path2, sizeof(o->path2), model[o->slot].directory);
            size_t len = strlen(model[o->slot].path);
            if (model[o->slot].directory && !strncmp(o->path2, model[o->slot].path, len) &&
                o->path2[len] == '/')
                return 0; /* not into itself */
            for (int i = 0; i < ENTRIES; i++) /* keep every path short */
                if (model[i].live && !strncmp(model[i].path, model[o->slot].path, len) &&
                    (model[i].path[len] == '/' || !model[i].path[len]) &&
                    strlen(o->path2) + strlen(model[i].path) - len > 100)
                    return 0;
        }
    } else if (r < 87) {
        o->kind = TRUNCATE;
        o->slot = pick_live(0, 0);
        if (o->slot >= 0)
            o->size = below(model[o->slot].size + 1);
    } else if (r < 95 && dirs < DIRS && free_slot >= 0) {
        o->kind = MKDIR;
        o->slot = free_slot;
        new_name(o->path, sizeof(o->path), 1);
    } else {
        o->kind = RMDIR;
        o->slot = pick_live(1, 1);
    }
    if (o->kind != CREATE && o->kind != MKDIR) {
        if (o->slot < 0)
            return 0;
        strcpy(o->path, model[o->slot].path);
    }
    return 1;
}
static void apply(const struct op *o)
{
    struct entry *e = &model[o->slot];
    switch (o->kind) {
    case CREATE:
    case MKDIR:
        e->live = 1;
        e->directory = o->kind == MKDIR;
        strcpy(e->path, o->path);
        e->size = o->size;
        e->seed = o->seed;
        break;
    case UNLINK:
    case RMDIR:
        e->live = 0;
        break;
    case RENAME: {
        size_t len = strlen(e->path);
        char old[128];
        strcpy(old, e->path);
        for (int i = 0; i < ENTRIES; i++)
            if (model[i].live && !strncmp(model[i].path, old, len) &&
                (model[i].path[len] == '/' || !model[i].path[len])) {
                char moved[256];
                snprintf(moved, sizeof(moved), "%s%s", o->path2, model[i].path + len);
                CHECK(strlen(moved) < sizeof(model[i].path)); /* choose() keeps paths short */
                memcpy(model[i].path, moved, strlen(moved) + 1);
            }
        break;
    }
    case TRUNCATE:
        e->size = o->size;
        break;
    }
}
static int perform(const struct op *o)
{
    static unsigned char block[16384];
    char path[400], path2[400];
    full(path, sizeof(path), o->path);
    full(path2, sizeof(path2), o->path2);
    switch (o->kind) {
    case CREATE: {
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0)
            return 0;
        for (uint32_t done = 0; done < o->size;) {
            uint32_t n = o->size - done < sizeof(block) ? o->size - done : (uint32_t)sizeof(block);
            for (uint32_t i = 0; i < n; i++)
                block[i] = pattern(o->seed, done + i);
            if (write(fd, block, n) != (ssize_t)n) {
                close(fd);
                return 0;
            }
            done += n;
        }
        return (!o->sync || !fsync(fd)) && !close(fd);
    }
    case UNLINK:
        return !unlink(path);
    case RENAME:
        return !rename(path, path2);
    case TRUNCATE:
        return !truncate(path, o->size);
    case MKDIR:
        return !mkdir(path, 0755);
    case RMDIR:
        return !rmdir(path);
    }
    return 0;
}
/* The client: performs operations until one fails, reporting each one. */
static void client(int report, uint64_t seed)
{
    rng = seed;
    for (;;) {
        struct op o;
        if (!choose(&o))
            continue;
        o.phase = 0;
        if (write(report, &o, sizeof(o)) != (ssize_t)sizeof(o))
            _exit(0);
        if (!perform(&o))
            _exit(0);
        apply(&o);
        o.phase = 1;
        if (write(report, &o, sizeof(o)) != (ssize_t)sizeof(o))
            _exit(0);
    }
}
static int file_holds(const char *relative, uint32_t size, uint32_t seed, uint32_t check_bytes)
{
    static unsigned char block[65536];
    char path[400];
    struct stat st;
    full(path, sizeof(path), relative);
    if (lstat(path, &st) || !S_ISREG(st.st_mode) || (uint32_t)st.st_size != size)
        return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint32_t done = 0;
    while (done < check_bytes) {
        uint32_t want = check_bytes - done < sizeof(block) ? check_bytes - done : sizeof(block);
        ssize_t n = read(fd, block, want);
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n; i++)
            if (block[i] != pattern(seed, done + (uint32_t)i)) {
                close(fd);
                return 0;
            }
        done += (uint32_t)n;
    }
    close(fd);
    return done == check_bytes;
}
static int exists(const char *relative, int directory)
{
    char path[400];
    struct stat st;
    full(path, sizeof(path), relative);
    return !lstat(path, &st) && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
}
/* Decides what the operation in progress at the kill left behind, and brings
 * the model and the volume to agree. Returns 1 if the result is one the
 * operation could have left, or 0 with WHY filled. */
static int resolve(const struct op *o, char *why, size_t size)
{
    stat_inflight[o->kind]++;
    struct entry *e = &model[o->slot];
    char path[400];
    struct stat st;
    switch (o->kind) {
    case CREATE:
        full(path, sizeof(path), o->path);
        if (lstat(path, &st))
            return 1;
        /* A file not yet closed may hold any prefix of its data. */
        stat_torn_create += (uint32_t)st.st_size != o->size;
        stat_inflight_done[o->kind] += (uint32_t)st.st_size == o->size;
        if (unlink(path)) {
            snprintf(why, size, "could not remove the half-written %s", o->path);
            return 0;
        }
        return 1;
    case UNLINK:
    case RMDIR: {
        int there = exists(o->path, o->kind == RMDIR);
        stat_inflight_done[o->kind] += !there;
        if (!there)
            e->live = 0;
        else if (o->kind == UNLINK && !file_holds(o->path, e->size, e->seed, e->size)) {
            snprintf(why, size, "%s survived an interrupted unlink but changed", o->path);
            return 0;
        }
        return 1;
    }
    case MKDIR:
        if (exists(o->path, 1)) {
            stat_inflight_done[o->kind]++;
            apply(o);
        }
        return 1;
    case RENAME: {
        int was = exists(o->path, e->directory), now = exists(o->path2, e->directory);
        if (was == now) {
            snprintf(why, size, "rename of %s to %s left %s", o->path, o->path2,
                     was ? "both names" : "neither name");
            return 0;
        }
        if (now) {
            stat_inflight_done[o->kind]++;
            apply(o);
        }
        return 1;
    }
    case TRUNCATE:
        full(path, sizeof(path), o->path);
        if (lstat(path, &st)) {
            snprintf(why, size, "%s vanished during a truncate", o->path);
            return 0;
        }
        if ((uint32_t)st.st_size == o->size) {
            stat_inflight_done[o->kind]++;
            apply(o);
        } else if ((uint32_t)st.st_size != e->size) {
            /* Neither size: note it, and carry on with what is there. */
            stat_odd_truncate++;
            uint32_t kept = (uint32_t)st.st_size < e->size ? (uint32_t)st.st_size : e->size;
            if (!file_holds(o->path, (uint32_t)st.st_size, e->seed,
                            kept < o->size ? kept : o->size)) {
                snprintf(why, size, "%s lost data below the truncate point", o->path);
                return 0;
            }
            if (truncate(path, o->size)) {
                snprintf(why, size, "could not truncate %s again", o->path);
                return 0;
            }
            e->size = o->size;
        }
        return 1;
    }
    return 1;
}
/* Every completed operation must be on the volume, and nothing else. */
static int verify(char *why, size_t size)
{
    for (int i = 0; i < ENTRIES; i++) {
        struct entry *e = &model[i];
        if (!e->live)
            continue;
        if (e->directory ? !exists(e->path, 1) : !file_holds(e->path, e->size, e->seed, e->size)) {
            snprintf(why, size, "%s %s is missing or changed", e->directory ? "directory" : "file",
                     e->path);
            return 0;
        }
    }
    /* Nothing removed may come back: count names per directory. */
    for (int d = -1; d < ENTRIES; d++) {
        if (d >= 0 && (!model[d].live || !model[d].directory))
            continue;
        const char *prefix = d >= 0 ? model[d].path : "";
        char path[400];
        if (d >= 0)
            full(path, sizeof(path), prefix);
        else
            snprintf(path, sizeof(path), "%s", view);
        int expected = 0, found = 0;
        size_t len = strlen(prefix);
        for (int i = 0; i < ENTRIES; i++) {
            if (!model[i].live)
                continue;
            const char *p = model[i].path;
            const char *rest = d >= 0 ? (strncmp(p, prefix, len) || p[len] != '/' ? NULL : p + len + 1)
                                      : p;
            expected += rest && !strchr(rest, '/');
        }
        DIR *dir = opendir(path);
        struct dirent *ent;
        while (dir && (ent = readdir(dir)))
            found += strcmp(ent->d_name, ".") && strcmp(ent->d_name, "..");
        if (dir)
            closedir(dir);
        if (found != expected) {
            snprintf(why, size, "%s holds %d names, %d expected", d >= 0 ? prefix : "the root",
                     found, expected);
            return 0;
        }
    }
    return 1;
}
static int live_entries(void)
{
    int n = 0;
    for (int i = 0; i < ENTRIES; i++)
        n += model[i].live;
    return n;
}
/* While the volume is not mounted the path is an ordinary empty directory. */
static int underlying_empty(void)
{
    DIR *d = opendir(view);
    struct dirent *e;
    int names = 0;
    while (d && (e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            names++;
            printf("INFO beside the volume: %s\n", e->d_name);
        }
    if (d)
        closedir(d);
    else
        printf("INFO the directory under the volume cannot be opened: %s\n", strerror(errno));
    return d && !names;
}
/* The control: change one byte of a completed file inside the volume image,
 * found by searching the image for the start of that file's contents. */
static void corrupt_one_byte(void)
{
    static unsigned char volume[IMAGE_BYTES];
    int fd = open(image, O_RDWR);
    CHECK(fd >= 0 && pread(fd, volume, sizeof(volume), 0) == (ssize_t)sizeof(volume));
    for (int i = 0; i < ENTRIES; i++) {
        struct entry *e = &model[i];
        unsigned char needle[64];
        if (!e->live || e->directory || e->size < 4096)
            continue;
        for (uint32_t k = 0; k < sizeof(needle); k++)
            needle[k] = pattern(e->seed, k);
        for (size_t at = 0; at + 4096 <= sizeof(volume); at += 512)
            if (!memcmp(volume + at, needle, sizeof(needle))) {
                unsigned char byte = (unsigned char)(volume[at + 1000] ^ 0x5a);
                CHECK(pwrite(fd, &byte, 1, (off_t)(at + 1000)) == 1 && !close(fd));
                printf("INFO control: byte 1000 of %s changed inside the image, behind the "
                       "driver's back\n", e->path);
                return;
            }
    }
    close(fd);
    printf("INFO control: no completed file found to change\n");
}
static void describe(const struct op *o, char *out, size_t size)
{
    if (o->phase)
        snprintf(out, size, "no operation in progress");
    else if (o->kind == RENAME)
        snprintf(out, size, "rename %s to %s in progress", o->path, o->path2);
    else if (o->kind == TRUNCATE)
        snprintf(out, size, "truncate %s from %u to %u bytes in progress", o->path,
                 model[o->slot].size, o->size);
    else
        snprintf(out, size, "%s %s in progress", kind_name[o->kind], o->path);
}
static void format_volume(void)
{
    unlink(image);
    int fd = open(image, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, IMAGE_BYTES) && !close(fd));
    char *mkfs[] = {MKFS, "-n", "CAMPAIGN", image, NULL};
    CHECK(run(mkfs, NULL, 0) == 0);
    memset(model, 0, sizeof(model));
}
static int check_volume(const char *mode, char *out, size_t size)
{
    char *args[] = {FSCK, (char *)mode, image, NULL};
    return run(args, out, size);
}
int main(int argc, char **argv)
{
    unsigned kills = 100;
    uint64_t seed = 1;
    int corrupt = 0;
    for (int i = 1; i < argc; i++) {
        if (i + 1 < argc && !strcmp(argv[i], "--kills"))
            kills = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--corrupt"))
            corrupt = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--seed"))
            seed = strtoull(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: test-exfat-campaign [--kills N] [--seed S] [--corrupt]\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    trace = getenv("QFUSE_CAMPAIGN_TRACE") != NULL;
    signal(SIGHUP, SIG_IGN); /* a long run outlives a dropped SSH session */
    /* Its own session and process group, so that signals meant for the shell
     * or SSH session that started it do not reach it. */
    if (getenv("QFUSE_CAMPAIGN_DETACH"))
        CHECK(setsid() != -1 || getpgrp() == getpid());
    alarm(kills * 40 + 120);
    CHECK(mkdtemp(folder));
    atexit(cleanup);
    snprintf(image, sizeof(image), "%s/volume.img", folder);
    snprintf(view, sizeof(view), "%s/view", folder);
    snprintf(state, sizeof(state), "%s/run", folder);
    CHECK(!mkdir(view, 0700) && !mkdir(state, 0700) && !setenv("QFUSE_STATE_DIR", state, 1));
    format_volume();
    start();
    uint64_t began = now_ms();
    int failed = 0;
    unsigned findings = 0, unrepairable = 0, lost = 0;
    char why[400] = "", report[8192];

    for (unsigned round = 1; round <= kills && !failed; round++) {
        int fds[2];
        CHECK(!pipe(fds));
        uint64_t round_seed = seed * 1000003ull + round;
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(fds[0]);
            client(fds[1], round_seed);
        }
        close(fds[1]);
        rng = round_seed ^ 0x5DEECE66Dull;
        unsigned target = 1 + below(40), completed = 0;
        long extra = (long)below(25);
        struct op o, pending = {.phase = 1};
        /* Follow the client until it has completed TARGET operations. */
        while (completed < target && read(fds[0], &o, sizeof(o)) == (ssize_t)sizeof(o)) {
            if (o.phase == 0)
                pending = o;
            else {
                apply(&o);
                pending.phase = 1;
                completed++;
                stat_ops++;
                stat_synced += o.kind == CREATE && o.sync;
            }
        }
        nap(extra);
        pid_t driver = driver_pid();
        CHECK(driver > 1);
        /* Freeze the client first, so that once the mount is gone it cannot
         * carry on in the directory underneath. A request it has already sent
         * stays inside the driver, which is then killed in the middle of it. */
        if (trace)
            fprintf(stderr, "TRACE round %u: stop client %d, kill driver %d (self %d)\n", round,
                    (int)child, (int)driver, (int)getpid());
        CHECK(!kill(child, SIGSTOP) && !kill(driver, SIGKILL));
        stat_kills++;
        uint64_t killed = now_ms();
        kill(child, SIGKILL);
        /* Collect what the client reported before it was stopped. On QNX a
         * stopped process that holds a file on the volume whose driver has
         * just been killed can stay stopped after SIGKILL, with the kill
         * request pending; it then never closes its end of the pipe. So the
         * reports are read without blocking, for at most 10 s. */
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        int reaped = 0, ended = 0;
        for (int wait = 0; wait < 1000 && !(reaped && ended); wait++) {
            ssize_t got = read(fds[0], &o, sizeof(o));
            if (got == (ssize_t)sizeof(o)) {
                if (o.phase == 0)
                    pending = o;
                else {
                    apply(&o);
                    pending.phase = 1;
                    stat_ops++;
                    stat_synced += o.kind == CREATE && o.sync;
                }
                continue;
            }
            ended |= got == 0;
            reaped |= waitpid(child, NULL, WNOHANG) == child;
            if (!(reaped && ended))
                nap(10);
        }
        close(fds[0]);
        if (!reaped) {
            stat_stuck_clients++;
            printf("INFO round %u: client %d is still stopped after SIGKILL; going on without it\n",
                   round, (int)child);
        }
        for (int i = 0; i < 400 && !unmounted(); i++)
            nap(25);
        CHECK(unmounted());
        mounted = 0;
        if (!underlying_empty()) {
            snprintf(why, sizeof(why), "round %u: something was written beside the volume", round);
            failed = 1;
            break;
        }

        if (corrupt && round == 1)
            corrupt_one_byte();
        char doing[300];
        describe(&pending, doing, sizeof(doing));
        int first = check_volume("-n", report, sizeof(report));
        stat_dirty += first != 0;
        if (first) {
            char *line = strstr(report, "ERROR");
            char *end = line ? strchr(line, '\n') : NULL;
            printf("INFO round %u: exfatfsck -n: %.*s (%s)\n", round,
                   line ? (int)(end ? end - line : (long)strlen(line)) : 0, line ? line : "", doing);
        }
        int repair = first ? check_volume("-p", report, sizeof(report)) : 0;
        int clean = check_volume("-n", report, sizeof(report)) == 0;
        stat_repaired += first && clean;
        if (!clean) {
            /* Recorded; the campaign goes on with a fresh volume. */
            printf("FINDING round %u: exfatfsck -p (status %d) could not repair the volume; %s\n",
                   round, repair, doing);
            findings++;
            unrepairable++;
            format_volume();
            start();
            continue;
        }
        start();
        uint64_t took = now_ms() - killed;
        recover_ms_total += took;
        if (took > recover_ms_max)
            recover_ms_max = took;
        char detail[300] = "";
        int found = 0;
        if (pending.phase == 0 && !resolve(&pending, detail, sizeof(detail)))
            found = 1;
        else if (!verify(detail, sizeof(detail)))
            found = 1;
        if (found) {
            printf("FINDING round %u: %s (%s)\n", round, detail, doing);
            findings++;
            lost++;
            char *halt[] = {MOUNTER, "stop", "--force", view, NULL};
            (void)run(halt, NULL, 0);
            mounted = 0;
            format_volume();
            start();
        }
        if (round % 10 == 0 || failed)
            printf("INFO round %u: %llu operations completed so far; %llu of %u volumes needed "
                   "repair; %d files and directories on the volume\n",
                   round, stat_ops, stat_dirty, round, live_entries());
    }
    if (failed)
        printf("INFO stopped: %s\n", why);
    else {
        char *args[] = {MOUNTER, "stop", view, NULL};
        int stopped = 1;
        for (int i = 0; stopped && i < 40; i++)
            if ((stopped = run(args, NULL, 0)))
                nap(250);
        mounted = stopped != 0;
        if (!stopped && check_volume("-n", report, sizeof(report)))
            snprintf(why, sizeof(why), "the volume needs repair after a clean stop"), failed = 1;
    }
    printf("INFO %llu kills in %llu s; %llu operations completed and kept (%llu of the files "
           "synced before closing); recovery including both checks: average %llu ms, slowest "
           "%llu ms\n",
           stat_kills, (unsigned long long)((now_ms() - began) / 1000), stat_ops, stat_synced,
           stat_kills ? recover_ms_total / stat_kills : 0, recover_ms_max);
    printf("INFO exfatfsck -n found errors after %llu of %llu kills; exfatfsck -p repaired %llu "
           "of them\n",
           stat_dirty, stat_kills, stat_repaired);
    printf("INFO operation in progress at the kill:");
    for (int k = 0; k < 6; k++)
        if (stat_inflight[k])
            printf(" %s %llu (completed %llu)", kind_name[k], stat_inflight[k],
                   stat_inflight_done[k]);
    printf("; half-written new files removed: %llu; truncates left at neither size: %llu\n",
           stat_torn_create, stat_odd_truncate);
    printf("INFO client processes left stopped after SIGKILL (a QNX effect, see the round's INFO "
           "line): %llu\n",
           stat_stuck_clients);
    printf("INFO findings: %u (volumes exfatfsck -p could not repair: %u; completed operations "
           "lost or changed: %u)\n",
           findings, unrepairable, lost);
    if (corrupt) {
        int seen = failed || findings;
        printf("%s the control's damage to the volume was reported\n", seen ? "PASS" : "FAIL");
        return !seen;
    }
    /* Two verdicts, because the driver's rename is not safe to interrupt
     * (see docs/guide/verification.md) and that must not hide the rest. */
    printf("%s %llu kills of the exFAT driver at random points: exfatfsck -p brought every "
           "volume back to a clean check\n",
           !failed && !unrepairable ? "PASS" : "FAIL", stat_kills);
    printf("%s every operation that had completed before a kill was still there afterwards\n",
           !failed && !lost ? "PASS" : "FAIL");
    return failed || findings;
}
