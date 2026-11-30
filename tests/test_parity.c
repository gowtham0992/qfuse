/* SPDX-License-Identifier: MIT
 * Fixed cases found by the random-operation test (test_random_ops.c).
 *
 * Each case is the shortest sequence the random test reduced a difference
 * to, or a neighbour of one found while probing the native rule. It is run
 * in an empty directory on QNX's own filesystem and in one behind a QFuse
 * mount of the passthrough example, and both must give the same results.
 * The native result is printed with each verdict.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MOUNT "/qfuse-parity"
#define USER 1000
static char base[64] = "/data/qfuse-parity.XXXXXX";
static char native_root[256], mount_root[512];
static const char *root;
static char *out;
static size_t used;
static pid_t server;
static int failures, passes;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL parity line %d: %s errno=%d (%s)\n", __LINE__, #x, errno,        \
                    strerror(errno));                                                              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static const char *P(const char *relative)
{
    static char path[4][700];
    static int turn;
    char *p = path[turn++ & 3];
    snprintf(p, 700, "%s/%s", root, relative);
    return p;
}
static void say(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    used += (size_t)vsnprintf(out + used, 600 - used, format, arguments);
    va_end(arguments);
    if (used > 599)
        used = 599;
}
/* Records a call's result: "ok", a positive value, or the errno name. */
static void got(const char *what, long result)
{
    int e = errno;
    if (result >= 0)
        say("%s %s; ", what, result ? "done" : "ok");
    else
        say("%s %s; ", what,
            e == EPERM ? "EPERM" : e == ENOENT ? "ENOENT" : e == EACCES ? "EACCES" :
            e == EEXIST ? "EEXIST" : e == ENOTDIR ? "ENOTDIR" : e == EISDIR ? "EISDIR" :
            e == EINVAL ? "EINVAL" : e == ELOOP ? "ELOOP" : e == ENOTEMPTY ? "ENOTEMPTY" :
            strerror(e));
}
static void mode_of(const char *relative)
{
    struct stat st;
    if (lstat(P(relative), &st))
        say("%s is absent; ", relative);
    else
        say("%s is %s %04o owner %d; ", relative,
            S_ISDIR(st.st_mode) ? "a directory" : S_ISLNK(st.st_mode) ? "a link" : "a file",
            (unsigned)(st.st_mode & 07777), (int)st.st_uid);
}
static void file(const char *relative, mode_t mode)
{
    int fd = open(P(relative), O_CREAT | O_WRONLY, 0666);
    CHECK(fd >= 0 && !close(fd) && !chmod(P(relative), mode));
}
static void as_user(void)
{
    CHECK(!setegid(USER) && !seteuid(USER));
}
static void as_root(void)
{
    int saved = errno;
    CHECK(!seteuid(0) && !setegid(0));
    errno = saved;
}

static void unlink_directory(void)
{
    CHECK(!mkdir(P("d"), 0755));
    got("unlink(d)", unlink(P("d")));
}
static void slash_on_a_file(void)
{
    struct stat st;
    file("f", 0644);
    got("open(f/)", open(P("f/"), O_RDONLY));
    got("stat(f/.)", stat(P("f/."), &st));
    got("chmod(f/.)", chmod(P("f/."), 0600));
    got("unlink(f/)", unlink(P("f/")));
    got("open(f/., O_CREAT|O_EXCL)", open(P("f/."), O_CREAT | O_EXCL | O_WRONLY, 0644));
    mode_of("f");
}
static void slash_on_a_new_name(void)
{
    got("open(n/, O_CREAT)", open(P("n/"), O_CREAT | O_WRONLY, 0644));
    got("open(n/., O_CREAT)", open(P("n/."), O_CREAT | O_WRONLY, 0644));
    got("symlink at n/", symlink("x", P("n/")));
    got("symlink at n/.", symlink("x", P("n/.")));
    mode_of("n");
}
static void slash_on_a_link(void)
{
    char text[64];
    struct stat st;
    file("f", 0644);
    CHECK(!mkdir(P("d"), 0755) && !symlink("f", P("lf")) && !symlink("d", P("ld")) &&
          !symlink("zz", P("lz")));
    got("lstat(lf/)", lstat(P("lf/"), &st));
    got("lstat(ld/)", lstat(P("ld/"), &st));
    say("which is %s; ", S_ISDIR(st.st_mode) ? "the directory" : "the link");
    got("readlink(lz/)", readlink(P("lz/"), text, sizeof(text)));
    got("readlink(f/)", readlink(P("f/"), text, sizeof(text)));
    got("unlink(ld/)", unlink(P("ld/")));
    got("mkdir(ld/)", mkdir(P("ld/"), 0755));
    got("mkdir(lz/)", mkdir(P("lz/"), 0755));
    mode_of("zz");
    got("rmdir(ld)", rmdir(P("ld")));
    got("rmdir(ld/)", rmdir(P("ld/")));
    mode_of("d");
    mode_of("ld");
}
/* readlink() into a buffer shorter than the target: POSIX returns at most
 * the buffer size and writes nothing past it. */
static void readlink_short_buffer(void)
{
    char text[8];
    CHECK(!symlink("abcdefghij", P("long")));
    memset(text, '#', sizeof(text));
    long n = readlink(P("long"), text, 4);
    got("readlink(long, 4 bytes)", n);
    say("returned %ld, buffer %.8s; ", n, text);
}
static void rmdir_dot(void)
{
    CHECK(!mkdir(P("d"), 0755));
    file("f", 0644);
    got("rmdir(d/.)", rmdir(P("d/.")));
    got("rmdir(n/.)", rmdir(P("n/.")));
    got("rmdir(f/.)", rmdir(P("f/.")));
    got("rmdir(d/)", rmdir(P("d/")));
}
static void sticky_on_a_new_file(void)
{
    got("open(f, O_CREAT, 01777)", open(P("f"), O_CREAT | O_WRONLY, 01777));
    mode_of("f");
    got("mkdir(d, 01777)", mkdir(P("d"), 01777));
    mode_of("d");
}
static void link_owner(void)
{
    CHECK(!chmod(root, 0777));
    as_user();
    got("symlink as user 1000", symlink("x", P("l")));
    as_root();
    mode_of("l");
}
static void existence_before_permission(void)
{
    CHECK(!mkdir(P("d"), 0755));
    file("d/f", 0666);
    as_user(); /* may search d, may not write to it */
    got("mkdir(d/f)", mkdir(P("d/f"), 0755));
    got("unlink(d/n)", unlink(P("d/n")));
    got("rmdir(d/n)", rmdir(P("d/n")));
    got("symlink at d/f", symlink("x", P("d/f")));
    got("rename(d/n, d/m)", rename(P("d/n"), P("d/m")));
    got("open(d/f, O_CREAT|O_RDWR)", open(P("d/f"), O_CREAT | O_RDWR, 0644));
    got("open(d/n, O_CREAT)", open(P("d/n"), O_CREAT | O_RDWR, 0644));
    got("unlink(d/f)", unlink(P("d/f")));
    as_root();
}
static void rename_through_a_link(void)
{
    CHECK(!mkdir(P("d"), 0755) && !symlink("d", P("ld")) && !symlink("zz", P("lz")) &&
          !symlink("loop", P("loop")));
    file("f", 0644);
    got("rename(f, ld/g)", rename(P("f"), P("ld/g")));
    mode_of("d/g");
    got("rename(d/g, lz/g)", rename(P("d/g"), P("lz/g")));
    got("rename(d/g, loop/g)", rename(P("d/g"), P("loop/g")));
}
static void rename_types(void)
{
    char text[8] = {0};
    CHECK(!mkdir(P("d"), 0755) && !mkdir(P("e"), 0755));
    file("f", 0644);
    int fd = open(P("f"), O_RDWR);
    CHECK(fd >= 0 && write(fd, "kept", 4) == 4);
    got("rename(d, f) with f open", rename(P("d"), P("f")));
    got("rename(f, d)", rename(P("f"), P("d")));
    got("rename(d/., e)", rename(P("d/."), P("e")));
    got("rename(d, e/.)", rename(P("d"), P("e/.")));
    got("rename(f, n/)", rename(P("f"), P("n/")));
    got("rename(f, n/.)", rename(P("f"), P("n/.")));
    got("rename(d, n/)", rename(P("d"), P("n/")));
    got("rename(n/., d)", rename(P("n/."), P("d")));
    got("rename(f, f)", rename(P("f"), P("f")));
    got("rename(f, f/.)", rename(P("f"), P("f/.")));
    CHECK(!symlink("nowhere", P("l")) && !symlink("loop", P("loop")));
    got("rename(l, l/.) with l dangling", rename(P("l"), P("l/.")));
    got("rename(loop, loop/.)", rename(P("loop"), P("loop/.")));
    CHECK(pread(fd, text, 4, 0) == 4 && !close(fd));
    say("f holds \"%s\"; ", text);
    mode_of("f");
}
static void rename_into_itself(void)
{
    CHECK(!mkdir(P("d"), 0755) && !mkdir(P("s"), 0700) && !symlink("d/x", P("l")));
    got("rename(d, d/x)", rename(P("d"), P("d/x")));
    got("rename(d, d/a/b)", rename(P("d"), P("d/a/b")));
    got("rename(d, l/y)", rename(P("d"), P("l/y")));
    as_user(); /* may not search s */
    got("rename(s, s/x) as user 1000", rename(P("s"), P("s/x")));
    as_root();
}
static void chown_by_the_owner(void)
{
    file("f", 0644);
    CHECK(!chown(P("f"), USER, USER));
    as_user();
    got("give the file to root", chown(P("f"), 0, USER));
    got("move it to a group the owner is not in", chown(P("f"), USER, 2000));
    got("move it to the owner's group", chown(P("f"), USER, USER));
    as_root();
    mode_of("f");
}
static void not_empty_before_permission(void)
{
    CHECK(!mkdir(P("p"), 0755) && !mkdir(P("p/full"), 0777) && !mkdir(P("p/empty"), 0777) &&
          !mkdir(P("p/other"), 0777));
    file("p/full/x", 0644);
    as_user(); /* may not write to p */
    got("rmdir(p/full)", rmdir(P("p/full")));
    got("rmdir(p/empty)", rmdir(P("p/empty")));
    got("rename(p/other, p/full)", rename(P("p/other"), P("p/full")));
    got("rename(p/other, p/empty)", rename(P("p/other"), P("p/empty")));
    got("rename(p/full/x, p/full/x)", rename(P("p/full/x"), P("p/full/x")));
    as_root();
}
static void sticky_directory(void)
{
    CHECK(!chmod(root, 01777));
    file("writable", 0666);
    file("private", 0644);
    CHECK(!mkdir(P("d"), 0777) && !mkdir(P("e"), 0755) && !mkdir(P("s"), 01755));
    file("s/private", 0644);
    as_user(); /* owns neither the directory nor these */
    got("unlink(writable)", unlink(P("writable")));
    got("unlink(private)", unlink(P("private")));
    got("rmdir(d)", rmdir(P("d")));
    got("rmdir(e)", rmdir(P("e")));
    got("unlink(s/private), s sticky and not writable", unlink(P("s/private")));
    as_root();
}
static void fsync_directory(void)
{
    CHECK(!mkdir(P("d"), 0755));
    int fd = open(P("d"), O_RDONLY);
    CHECK(fd >= 0);
    got("fsync(directory)", fsync(fd));
    close(fd);
}
static void empty_write_past_the_end(void)
{
    file("f", 0644);
    int a = open(P("f"), O_RDWR), b = open(P("f"), O_RDWR);
    CHECK(a >= 0 && b >= 0);
    got("pwrite of 0 bytes at 50000", pwrite(a, "", 0, 50000));
    say("lseek(SEEK_END) on another descriptor gives %lld; ", (long long)lseek(b, 0, SEEK_END));
    close(a);
    close(b);
}
static void empty_append(void)
{
    char text[8] = {0};
    file("f", 0644);
    int fd = open(P("f"), O_RDWR | O_APPEND);
    CHECK(fd >= 0 && pwrite(fd, "abcdef", 6, 0) == 6);
    got("write of 0 bytes with O_APPEND", write(fd, "", 0));
    say("a read then returns %d bytes; ", (int)read(fd, text, 6));
    close(fd);
}
static void special_bits(void)
{
    file("w", 0666);
    file("t", 0666);
    file("r", 0666);
    file("z", 0666);
    int w = open(P("w"), O_RDWR), r = open(P("r"), O_RDWR), z = open(P("z"), O_RDWR);
    CHECK(w >= 0 && r >= 0 && z >= 0 && !chmod(P("w"), 07777) && !chmod(P("t"), 07777) &&
          !chmod(P("r"), 07777) && !chmod(P("z"), 07777));
    CHECK(write(r, "x", 1) == 1);
    as_user();
    CHECK(write(w, "x", 1) == 1 && !truncate(P("t"), 5) && write(z, "x", 0) == 0);
    as_root();
    file("o", 0666);
    CHECK(!chmod(P("o"), 07777));
    as_user();
    got("open(O_WRONLY|O_TRUNC) by user 1000", open(P("o"), O_WRONLY | O_TRUNC));
    as_root();
    mode_of("o");
    say("after a write by user 1000: ");
    mode_of("w");
    say("after a truncate by user 1000: ");
    mode_of("t");
    say("after a write of nothing by user 1000: ");
    mode_of("z");
    say("after a write by root: ");
    mode_of("r");
    close(w);
    close(r);
    close(z);
}

static void empty(const char *path, int keep)
{
    DIR *d = opendir(path);
    struct dirent *e;
    if (d) {
        while ((e = readdir(d))) {
            char child[900];
            struct stat st;
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            if (!lstat(child, &st) && S_ISDIR(st.st_mode)) {
                chmod(child, 0700);
                empty(child, 0);
            } else
                unlink(child);
        }
        closedir(d);
    }
    if (!keep)
        rmdir(path);
}
static void run(const char *name, void (*body)(void))
{
    char native[600] = "", mount[600] = "";
    const char *roots[2] = {native_root, mount_root};
    char *texts[2] = {native, mount};
    for (int side = 0; side < 2; side++) {
        root = roots[side];
        out = texts[side];
        used = 0;
        empty(root, 1);
        CHECK(!chmod(root, 0755));
        body();
        for (int fd = 3; fd < 32; fd++)
            close(fd);
    }
    int same = !strcmp(native, mount);
    failures += !same;
    passes += same;
    if (same)
        printf("PASS %s: %s\n", name, native);
    else
        printf("FAIL %s\n     natively:          %s\n     through the mount: %s\n", name, native,
               mount);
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
    if (!strncmp(base, "/data/qfuse-parity.", 19) && !strchr(base, 'X'))
        empty(base, 0);
}
static void timeout_test(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
int main(void)
{
    struct stat st;
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, timeout_test);
    alarm(180);
    umask(022);
    CHECK(mkdtemp(base));
    atexit(cleanup);
    CHECK(!chmod(base, 0755));
    snprintf(native_root, sizeof(native_root), "%s/native", base);
    snprintf(mount_root, sizeof(mount_root), "%s/mounted", base);
    CHECK(!mkdir(native_root, 0755) && !mkdir(mount_root, 0755));
    snprintf(mount_root, sizeof(mount_root), MOUNT "%s/mounted", base);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0)
            dup2(quiet, STDERR_FILENO);
        execl("/data/qfuse/qfuse-passthrough", "passthrough", "-f", "-o", "allow_other", MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; stat(mount_root, &st); i++) {
        CHECK(i < 100 && waitpid(server, NULL, WNOHANG) != server);
        nap(100);
    }
    run("unlink of a directory", unlink_directory);
    run("a file named with a trailing / or /.", slash_on_a_file);
    run("a new name with a trailing / or /.", slash_on_a_new_name);
    run("a symlink named with a trailing /", slash_on_a_link);
    run("readlink into a buffer shorter than the target", readlink_short_buffer);
    run("rmdir of dir/.", rmdir_dot);
    run("no sticky bit on a new file", sticky_on_a_new_file);
    run("a symlink belongs to the user who made it", link_owner);
    run("EEXIST and ENOENT come before EACCES", existence_before_permission);
    run("rename into a symlinked directory", rename_through_a_link);
    run("rename between files and directories", rename_types);
    run("rename of a directory into itself", rename_into_itself);
    run("chown by the owner", chown_by_the_owner);
    run("removal from a directory the user cannot write", not_empty_before_permission);
    run("removal from a sticky directory", sticky_directory);
    run("fsync of a directory", fsync_directory);
    run("a write of nothing past the end", empty_write_past_the_end);
    run("a write of nothing with O_APPEND", empty_append);
    run("set-ID and sticky bits after a write", special_bits);
    alarm(0);
    printf("INFO %d of %d cases gave the same results natively and through the mount\n", passes,
           passes + failures);
    return failures ? 1 : 0;
}
