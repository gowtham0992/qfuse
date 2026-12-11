/* SPDX-License-Identifier: MIT
 * Open edge cases compared with the native filesystem, and behaviour past the
 * node-index and directory-snapshot limits. Each headline check reports its
 * own PASS or FAIL so the test is also usable as a negative control.
 */
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
/* The default node index holds 8,192 paths; go past it. */
#define FILES 8392
#define CASES 5
struct outcome {
    int opened, error, wrote, exists;
    long long size;
    unsigned mode;
};
static struct outcome *shared;
static pid_t server;
static char root[] = "/data/qfuse-limits.XXXXXX";
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL limits line %d: %s errno=%d\n", __LINE__, #x, errno);            \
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
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
        server = 0;
    }
}
static void remove_tree(void)
{
    char path[512];
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "%s/many/f%05d", root, i);
        unlink(path);
    }
    static const char *names[] = {"many/late",  "many",       "native/root.txt", "native/own.txt",
                                  "native/new", "native",     "view/root.txt",   "view/own.txt",
                                  "view/new",   "view",       "anchor",          "created",
                                  "opens.log"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        snprintf(path, sizeof(path), "%s/%s", root, names[i]);
        if (unlink(path))
            rmdir(path);
    }
    rmdir(root);
}
static void cleanup(void)
{
    stop();
    remove_tree();
}
static void timeout_test(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
/* Runs in a child that has already dropped to an ordinary user where needed. */
static void run_case(int which, const char *dir, struct outcome *out)
{
    char path[1024];
    struct stat st;
    memset(out, 0, sizeof(*out));
    int flags = which == 0 || which == 1 ? O_RDONLY | O_TRUNC : O_WRONLY | O_TRUNC;
    if (which == 4) {
        snprintf(path, sizeof(path), "%s/new", dir);
        flags = O_CREAT | O_EXCL | O_WRONLY;
    } else
        snprintf(path, sizeof(path), "%s/%s", dir, which == 0 || which == 2 ? "root.txt" : "own.txt");
    errno = 0;
    int fd = open(path, flags, 0444);
    out->error = errno;
    out->opened = fd >= 0;
    if (fd >= 0 && which == 4)
        out->wrote = (int)write(fd, "x", 1);
    if (fd >= 0)
        close(fd);
    out->exists = !stat(path, &st);
    if (out->exists) {
        out->size = st.st_size;
        out->mode = st.st_mode & 0777;
    }
}
static void prepare_cases(const char *dir)
{
    char path[1024];
    CHECK(!mkdir(dir, 0777) && !chmod(dir, 0777));
    snprintf(path, sizeof(path), "%s/root.txt", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "0123456789", 10) == 10 && !close(fd));
    snprintf(path, sizeof(path), "%s/own.txt", dir);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "0123456789", 10) == 10 && !close(fd) && !chown(path, 1000, 1000));
}
static void run_cases(const char *dir, struct outcome *out)
{
    for (int which = 0; which < CASES; which++) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (setgid(1000) || setuid(1000))
                _exit(3);
            run_case(which, dir, &out[which]);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(280);
    shared = mmap(NULL, 2 * CASES * sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON,
                  -1, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(mkdtemp(root) && !chmod(root, 0755));
    char path[1024], view[512];
    snprintf(path, sizeof(path), "%s/many", root);
    CHECK(!mkdir(path, 0755));
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "%s/many/f%05d", root, i);
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        CHECK(fd >= 0 && !close(fd));
    }
    snprintf(path, sizeof(path), "%s/anchor", root);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "anchored", 8) == 8 && !close(fd));
    snprintf(path, sizeof(path), "%s/native", root);
    prepare_cases(path);
    snprintf(path, sizeof(path), "%s/view", root);
    prepare_cases(path);

    server = fork();
    CHECK(server >= 0);
    if (!server) {
        setenv("QFUSE_DIR_STAT_FULL", "1", 1);
        char log[512];
        snprintf(log, sizeof(log), "%s/opens.log", root);
        setenv("QFUSE_OPEN_LOG", log, 1);
        const char *binary = getenv("QFUSE_INFLIGHT_BINARY");
        execl(binary ? binary : "/data/qfuse/qfuse-inflight", "inflight", "-f", "-o", "allow_other", "/qfuse-limits",
              NULL);
        _exit(127);
    }
    snprintf(view, sizeof(view), "/qfuse-limits%s", root);
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(view, &st))
            break;
        CHECK(i < 199);
        struct timespec t = {0, 100000000};
        nanosleep(&t, NULL);
    }

    /* Metadata operations need no filesystem handle. They must not reach the
     * filesystem's open callback, while an ordinary read must. */
    char log[512], anchor_view[1024];
    snprintf(log, sizeof(log), "%s/opens.log", root);
    snprintf(anchor_view, sizeof(anchor_view), "%s/anchor", view);
    unlink(log);
    struct stat st;
    int metadata_ok = !stat(anchor_view, &st) && st.st_size == 8 && !lstat(anchor_view, &st) &&
                      !access(anchor_view, R_OK) && !chmod(anchor_view, 0640) &&
                      !stat(anchor_view, &st) && (st.st_mode & 0777) == 0640;
    struct stat logged;
    int metadata_opens = stat(log, &logged) ? 0 : (int)logged.st_size;
    fd = open(anchor_view, O_RDONLY);
    char probe[8];
    int read_ok = fd >= 0 && read(fd, probe, sizeof(probe)) == 8 && !close(fd);
    int read_opens = !stat(log, &logged) && logged.st_size > 0;
    if (!metadata_ok || metadata_opens || !read_ok || !read_opens)
        fprintf(stderr, "metadata ok=%d logged bytes=%d; read ok=%d logged=%d\n", metadata_ok,
                metadata_opens, read_ok, read_opens);
    verdict(metadata_ok && !metadata_opens && read_ok && read_opens,
            "stat, lstat, access and chmod need no filesystem open; a read still opens");

    /* Open edge cases: identical outcome natively and through the mount. */
    snprintf(path, sizeof(path), "%s/native", root);
    run_cases(path, shared);
    snprintf(path, sizeof(path), "%s/view", view);
    run_cases(path, shared + CASES);
    static const char *labels[CASES] = {"read-only open with O_TRUNC by a reader",
                                        "read-only open with O_TRUNC by the owner",
                                        "write open with O_TRUNC by a reader",
                                        "write open with O_TRUNC by the owner",
                                        "creating a mode 0444 file for writing"};
    int same = 1;
    for (int i = 0; i < CASES; i++) {
        struct outcome *n = &shared[i], *m = &shared[CASES + i];
        if (memcmp(n, m, sizeof(*n))) {
            same = 0;
            fprintf(stderr,
                    "%s: native opened=%d errno=%d wrote=%d exists=%d size=%lld mode=%o; "
                    "mounted opened=%d errno=%d wrote=%d exists=%d size=%lld mode=%o\n",
                    labels[i], n->opened, n->error, n->wrote, n->exists, n->size, n->mode,
                    m->opened, m->error, m->wrote, m->exists, m->size, m->mode);
        }
    }
    verdict(same, "five open edge cases give the native result, errno, size and mode");
    struct outcome *reader = &shared[CASES], *denied = &shared[CASES + 2];
    verdict(reader->size == 10 && denied->size == 10 && !denied->opened && denied->error == EACCES,
            "a caller without write permission cannot truncate through the mount");

    /* Keep one descriptor open across the index churn below. */
    snprintf(path, sizeof(path), "%s/anchor", view);
    int anchor = open(path, O_RDONLY);
    struct stat anchored;
    CHECK(anchor >= 0 && !fstat(anchor, &anchored));

    /* One directory larger than a metadata-carrying snapshot can hold. */
    snprintf(path, sizeof(path), "%s/many", view);
    DIR *stream = opendir(path);
    CHECK(stream);
    int flags = dircntl(stream, D_GETFLAG);
    CHECK(flags >= 0 && !dircntl(stream, D_SETFLAG, flags | D_FLAG_STAT));
    int listed = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(stream))) {
        listed += entry->d_name[0] == 'f';
        errno = 0;
    }
    int listing_error = errno;
    closedir(stream);
    if (listed != FILES)
        fprintf(stderr, "listed %d of %d entries, errno=%d\n", listed, FILES, listing_error);
    verdict(listed == FILES && !listing_error,
            "a directory of 8,392 entries lists completely when metadata batching cannot fit");

    /* Touch more distinct paths than the node index holds. */
    int reached = 0, first_error = 0;
    for (int i = 0; i < FILES; i++) {
        struct stat st;
        snprintf(path, sizeof(path), "%s/many/f%05d", view, i);
        if (!lstat(path, &st))
            reached++;
        else if (!first_error)
            first_error = errno;
    }
    if (reached != FILES)
        fprintf(stderr, "reached %d of %d paths, first errno=%d\n", reached, FILES, first_error);
    snprintf(path, sizeof(path), "%s/many/late", root);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "late", 4) == 4 && !close(fd));
    char bytes[16] = {0};
    snprintf(path, sizeof(path), "%s/many/late", view);
    fd = open(path, O_RDONLY);
    int late_ok = fd >= 0 && read(fd, bytes, sizeof(bytes)) == 4 && !memcmp(bytes, "late", 4);
    int late_error = errno;
    if (fd >= 0)
        close(fd);
    snprintf(path, sizeof(path), "%s/created", view);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    int create_ok = fd >= 0 && write(fd, "new", 3) == 3 && !close(fd);
    if (!late_ok || !create_ok)
        fprintf(stderr, "after the index filled: read new path ok=%d errno=%d, create ok=%d\n",
                late_ok, late_error, create_ok);
    verdict(reached == FILES && late_ok && create_ok,
            "paths beyond the 8,192-entry node index remain reachable, and new files open and "
            "create");
    struct stat again, by_path;
    memset(bytes, 0, sizeof(bytes));
    snprintf(path, sizeof(path), "%s/anchor", view);
    int held = pread(anchor, bytes, sizeof(bytes), 0) == 8 && !memcmp(bytes, "anchored", 8) &&
               !fstat(anchor, &again) && again.st_ino == anchored.st_ino && !lstat(path, &by_path) &&
               by_path.st_ino == anchored.st_ino;
    verdict(held, "a descriptor held open across the churn keeps its data and inode identity");
    CHECK(!close(anchor));

    /* An unprivileged user opening handles until it is refused must be told
     * EMFILE, and must not be able to lock root out of the mount. */
    struct hold {
        int count, error, ready;
    } *holds = mmap(NULL, 3 * sizeof(struct hold), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON,
                    -1, 0);
    CHECK(holds != MAP_FAILED);
    snprintf(path, sizeof(path), "%s/many.txt", root);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && !close(fd) && !chmod(root, 0755));
    snprintf(path, sizeof(path), "%s/many.txt", view);
    pid_t holders[3];
    for (int h = 0; h < 3; h++) {
        holders[h] = fork();
        CHECK(holders[h] >= 0);
        if (!holders[h]) {
            struct rlimit most;
            if (!getrlimit(RLIMIT_NOFILE, &most)) {
                most.rlim_cur = most.rlim_max;
                setrlimit(RLIMIT_NOFILE, &most);
            }
            if (setgid(1000) || setuid(1000))
                _exit(3);
            while (holds[h].count < 400) {
                if (open(path, O_RDONLY) < 0) {
                    holds[h].error = errno;
                    break;
                }
                holds[h].count++;
            }
            holds[h].ready = 1;
            pause();
            _exit(0);
        }
        for (int i = 0; i < 400 && !holds[h].ready; i++)
            nap(50);
    }
    int user_total = holds[0].count + holds[1].count + holds[2].count, refused = 0;
    for (int h = 0; h < 3; h++)
        refused |= holds[h].error;
    fd = open(path, O_RDONLY);
    int root_error = fd < 0 ? errno : 0;
    if (fd >= 0)
        close(fd);
    for (int h = 0; h < 3; h++) {
        kill(holders[h], SIGKILL);
        waitpid(holders[h], NULL, 0);
    }
    printf("INFO an unprivileged user held %d handles and was refused with errno %d; root's open "
           "then gave errno %d\n",
           user_total, refused, root_error);
    verdict(refused == EMFILE && !root_error,
            "a user who exhausts the open-file limit gets EMFILE and root can still open");

    /* The same through openfd(), which makes a handle from an open descriptor
     * without another open(). */
    memset(holds, 0, 3 * sizeof(struct hold));
    for (int h = 0; h < 3; h++) {
        holders[h] = fork();
        CHECK(holders[h] >= 0);
        if (!holders[h]) {
            struct rlimit most;
            if (!getrlimit(RLIMIT_NOFILE, &most)) {
                most.rlim_cur = most.rlim_max;
                setrlimit(RLIMIT_NOFILE, &most);
            }
            if (setgid(1000) || setuid(1000))
                _exit(3);
            int first = open(path, O_RDONLY);
            if (first < 0)
                holds[h].error = errno;
            while (first >= 0 && holds[h].count < 400) {
                if (openfd(first, O_RDONLY) < 0) {
                    holds[h].error = errno;
                    break;
                }
                holds[h].count++;
            }
            holds[h].ready = 1;
            pause();
            _exit(0);
        }
        for (int i = 0; i < 400 && !holds[h].ready; i++)
            nap(50);
    }
    user_total = holds[0].count + holds[1].count + holds[2].count;
    refused = holds[0].error | holds[1].error | holds[2].error;
    fd = open(path, O_RDONLY);
    root_error = fd < 0 ? errno : 0;
    if (fd >= 0)
        close(fd);
    for (int h = 0; h < 3; h++) {
        kill(holders[h], SIGKILL);
        waitpid(holders[h], NULL, 0);
    }
    printf("INFO an unprivileged user made %d handles with openfd() and stopped with errno %d; "
           "root's open then gave errno %d\n",
           user_total, refused, root_error);
    verdict(user_total > 500 && refused == EMFILE && !root_error,
            "a user who makes handles with openfd() gets EMFILE and root can still open");

    kill(server, SIGTERM);
    int status;
    CHECK(waitpid(server, &status, 0) == server && WIFEXITED(status) && !WEXITSTATUS(status));
    server = 0;
    alarm(0);
    return failures ? 1 : 0;
}
