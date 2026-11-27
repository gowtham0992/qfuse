/* SPDX-License-Identifier: MIT
 * Attribute cache (-o attr_timeout=N,entry_timeout=N). The filesystem is the
 * upstream passthrough example over a native directory, so the test can
 * change a file behind the mount's back as well as through it.
 *
 * With a 2 second timeout:
 *   - a change made behind the mount's back is not seen at once (this is what
 *     shows the cache is in use) and is seen after the timeout;
 *   - every change made through the mount is seen at once: write, truncate,
 *     chmod, rename, unlink, create, mkdir, rmdir;
 *   - a name that did not exist is never remembered.
 * Without the option nothing is kept: the change behind the mount's back is
 * seen at once. Times for a stat loop are printed for both, not judged.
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
#define MOUNT "/qfuse-cache"
#define FILES 200
#define PASSES 10
static char source[64] = "/data/qfuse-cache.XXXXXX";
static pid_t server;
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL cache line %d: %s errno=%d\n", __LINE__, #x, errno);             \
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
static const char *native(const char *name)
{
    static char path[4][256];
    static int turn;
    char *out = path[turn++ & 3];
    snprintf(out, 256, "%s/%s", source, name);
    return out;
}
static const char *view(const char *name)
{
    static char path[4][256];
    static int turn;
    char *out = path[turn++ & 3];
    snprintf(out, 256, MOUNT "%s/%s", source, name);
    return out;
}
static void put(const char *path, int flags, const char *text)
{
    int fd = open(path, flags, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd));
}
static long long size_of(const char *path)
{
    struct stat st;
    return stat(path, &st) ? -1 : (long long)st.st_size;
}
static void stop_server(void)
{
    if (server > 0) {
        kill(server, SIGTERM);
        for (int i = 0; i < 100 && waitpid(server, NULL, WNOHANG) == 0; i++)
            nap(50);
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
        server = 0;
    }
}
static void cleanup(void)
{
    stop_server();
    char command[160];
    snprintf(command, sizeof(command), "rm -rf %s", source);
    if (strncmp(source, "/data/qfuse-cache.", 18) == 0 && !strchr(source, 'X'))
        (void)system(command);
}
static void timeout_test(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static int start_server(const char *options)
{
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0)
            dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-passthrough", "passthrough", "-f", "-o", options, MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; i < 100; i++) {
        struct stat st;
        if (!stat(view("base"), &st))
            return 1;
        if (waitpid(server, NULL, WNOHANG) == server) {
            server = 0;
            return 0;
        }
        nap(100);
    }
    return 0;
}
static int64_t stat_loop(void)
{
    char name[32];
    struct stat st;
    int64_t start = now_ms();
    for (int pass = 0; pass < PASSES; pass++)
        for (int i = 0; i < FILES; i++) {
            snprintf(name, sizeof(name), "many/f%03d", i);
            CHECK(!lstat(view(name), &st));
        }
    return now_ms() - start;
}
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout_test);
    alarm(180);
    CHECK(mkdtemp(source));
    atexit(cleanup);
    CHECK(!chmod(source, 0755));
    put(native("base"), O_WRONLY | O_CREAT, "0123456789");
    put(native("gone-later"), O_WRONLY | O_CREAT, "x");
    CHECK(!mkdir(native("many"), 0755));
    for (int i = 0; i < FILES; i++) {
        char name[32];
        snprintf(name, sizeof(name), "many/f%03d", i);
        put(native(name), O_WRONLY | O_CREAT, "x");
    }

    /* Control: no cache. */
    CHECK(start_server("rw"));
    CHECK(size_of(view("base")) == 10);
    put(native("base"), O_WRONLY | O_APPEND, "0123456789");
    long long uncached = size_of(view("base"));
    int64_t plain_ms = stat_loop();
    stop_server();
    printf("INFO no cache: a file grown behind the mount from 10 to 20 bytes is reported as %lld "
           "at once\n",
           uncached);

    int mounted = start_server("rw,attr_timeout=2,entry_timeout=2");
    verdict(mounted, "a mount with -o attr_timeout=2,entry_timeout=2 starts");
    if (!mounted)
        return 1;
    /* Behind the mount's back: kept, then seen. */
    CHECK(size_of(view("base")) == 20);
    put(native("base"), O_WRONLY | O_APPEND, "0123456789");
    long long kept = size_of(view("base"));
    struct stat st;
    CHECK(!stat(view("gone-later"), &st) && !unlink(native("gone-later")));
    int kept_name = !stat(view("gone-later"), &st);
    int64_t cached_ms = stat_loop();
    nap(2300);
    long long later = size_of(view("base"));
    int gone = stat(view("gone-later"), &st) == -1 && errno == ENOENT;
    printf("INFO 2 s cache: a file grown behind the mount from 20 to 30 bytes is reported as %lld "
           "at once and %lld after 2.3 s; a file removed behind it is %s at once and %s after 2.3 "
           "s\n",
           kept, later, kept_name ? "still there" : "gone", gone ? "gone" : "still there");

    /* Through the mount: seen at once. */
    put(view("base"), O_WRONLY | O_APPEND, "01234");
    long long written = size_of(view("base"));
    CHECK(!truncate(view("base"), 3));
    long long cut = size_of(view("base"));
    CHECK(!chmod(view("base"), 0600) && !stat(view("base"), &st));
    int mode = st.st_mode & 0777;
    CHECK(!rename(view("base"), view("moved")));
    int old_gone = stat(view("base"), &st) == -1 && errno == ENOENT;
    int new_there = size_of(view("moved")) == 3;
    CHECK(!unlink(view("moved")));
    int unlinked = stat(view("moved"), &st) == -1 && errno == ENOENT;
    int absent = stat(view("made"), &st) == -1 && errno == ENOENT;
    put(view("made"), O_WRONLY | O_CREAT | O_EXCL, "abc");
    int created = size_of(view("made")) == 3;
    CHECK(!mkdir(view("dir"), 0755));
    int made_dir = !stat(view("dir"), &st) && S_ISDIR(st.st_mode);
    CHECK(!rmdir(view("dir")));
    int removed_dir = stat(view("dir"), &st) == -1 && errno == ENOENT;
    /* A name that did not exist appears as soon as it is created natively. */
    int missing = stat(view("appears"), &st) == -1 && errno == ENOENT;
    put(native("appears"), O_WRONLY | O_CREAT, "hello");
    long long appeared = size_of(view("appears"));
    stop_server();

    printf("INFO through the mount: after appending 5 bytes the size is %lld, after truncate to 3 "
           "it is %lld, after chmod the mode is %o\n",
           written, cut, (unsigned)mode);
    printf("INFO %d lstat calls of %d files: %lld ms without the cache, %lld ms with it (not "
           "judged; the filesystem here is local)\n",
           FILES * PASSES, FILES, (long long)plain_ms, (long long)cached_ms);
    verdict(uncached == 20, "without the option a change behind the mount is seen at once");
    verdict(kept == 20 && kept_name,
            "with it, a change behind the mount is not seen at once: the cache is in use");
    verdict(later == 30 && gone, "and is seen once the timeout has passed");
    verdict(written == 35 && cut == 3 && mode == 0600,
            "write, truncate and chmod through the mount are seen at once");
    verdict(old_gone && new_there && unlinked, "so are rename and unlink");
    verdict(absent && created && made_dir && removed_dir, "so are create, mkdir and rmdir");
    verdict(missing && appeared == 5, "a name that did not exist is not remembered");
    alarm(0);
    return failures ? 1 : 0;
}
