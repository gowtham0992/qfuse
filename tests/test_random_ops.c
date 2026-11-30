/* SPDX-License-Identifier: MIT
 * Seeded random operations, compared with QNX's own filesystem.
 *
 * Two empty directories sit side by side on the guest's native filesystem.
 * One is used directly. The other is used through a QFuse mount of the
 * upstream passthrough example. A generator seeded with a number produces a
 * list of operations; each is run on both, and the return value, errno, data
 * read, attributes and directory listings must be the same. Every 250
 * operations and at the end of a seed the two trees are walked and compared
 * name by name and byte by byte.
 *
 * About one operation in seven runs as user 1000 rather than root, so
 * permission results are compared as well.
 *
 * When the two differ, the list is reduced: operations are removed while the
 * difference remains, and the shortest list found is printed with both
 * results for each step.
 *
 * One libfuse behaviour is kept out of the comparison, because it is how the
 * FUSE model works (docs/guide/profile.md): a file removed while it is open
 * is renamed to a hidden name until it is closed. Hidden names are left out
 * of listings, and handles to removed files are closed before a rmdir or
 * rename, which would otherwise see the hidden name.
 *
 * A directory removed while it is open is not kept either: natively its
 * descriptor still answers fstat and fchmod, through a mount it fails. Handles
 * to removed directories are closed as soon as the directory is removed.
 *
 * Sticky directories are left to the fixed cases in test_parity.c. Natively a
 * sticky directory lets a user remove a file the user may write, or a
 * symlink, without write permission on the directory; QFuse still asks for
 * that permission, so no mode here has the sticky bit. Set-ID bits are used.
 *
 * One errno is not compared exactly: see refused_both() below.
 *
 * One native behaviour is deliberately not copied, and is skipped: QNX's own
 * filesystem lets a user who does not own a file change its group to one of
 * the user's groups. QFuse lets only the owner do that.
 *
 *   test-random-ops [--seed N] [--seeds N] [--ops N] [--survey] [--faulty]
 *
 * --survey does not stop at the first difference: it reduces and prints each
 * new kind once and goes on to the next seed.
 *
 * --faulty mounts the same passthrough source linked with a truncate that
 * leaves the file one byte long when asked for a length that is 5 more than a
 * multiple of 13. The test must then report a difference and reduce it; it
 * exits 0 only if it did.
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
#define MOUNT "/qfuse-random"
#define HIDDEN ".qfuse-hidden."
#define SLOTS 4
#define MAX_OPS 20000
#define USER 1000
#define BIG (256 * 1024)
enum kind {
    OPEN, CLOSE, WRITE, PWRITE, READ, PREAD, LSEEK, FTRUNCATE, FSTAT, FSYNC, DUP, FCHMOD,
    MKDIR, RMDIR, UNLINK, RENAME, STAT, LSTAT, TRUNCATE, CHMOD, CHOWN, SYMLINK, READLINK,
    READDIR, ACCESS, UTIMENS, KINDS
};
static const char *const kind_name[KINDS] = {
    "open", "close", "write", "pwrite", "read", "pread", "lseek", "ftruncate", "fstat", "fsync",
    "dup", "fchmod", "mkdir", "rmdir", "unlink", "rename", "stat", "lstat", "truncate", "chmod",
    "chown", "symlink", "readlink", "readdir", "access", "utimens"};
/* How often each kind is chosen, out of the total. */
static const int weight[KINDS] = {20, 3, 9, 5, 7, 5, 4, 3, 4, 1, 2, 2, 7, 4, 6,
                                  7,  6, 3, 3, 3, 2, 3, 2, 4, 2, 2};
struct op {
    uint8_t kind, user, slot, slot2;
    int flags, whence;
    mode_t mode;
    int64_t offset;
    uint32_t length, data;
    char path[96], path2[96];
};
struct side {
    char root[512];
    int fd[SLOTS];
};
static struct op ops[MAX_OPS];
static struct side native_side, mount_side;
static char base[64] = "/data/qfuse-random.XXXXXX";
static pid_t server;
static int faulty, survey;
static unsigned long long calls[KINDS], succeeded[KINDS], total_ops, tree_checks, skipped, other_reason;
static unsigned char errno_seen[256];
static char buffer[2][BIG];
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL random-ops line %d: %s errno=%d (%s)\n", __LINE__, #x, errno,    \
                    strerror(errno));                                                              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

/* ---- generator ---- */
static uint64_t state;
static uint32_t rnd(void)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (uint32_t)(state >> 16);
}
static uint32_t below(uint32_t n)
{
    return rnd() % n;
}
static const char *const names[] = {"a", "b", "c", "d", "e"};
static void make_path(char *out, size_t size)
{
    uint32_t shape = below(100);
    int depth = shape < 50 ? 1 : shape < 85 ? 2 : 3;
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < depth; i++) {
        uint32_t twist = below(100);
        const char *name = names[below(5)];
        if (i && twist < 3) /* a/./b */
            used += (size_t)snprintf(out + used, size - used, "./");
        else if (twist < 6) /* x/../b: x has to be a directory */
            used += (size_t)snprintf(out + used, size - used, "%s/../", names[below(5)]);
        else if (i && twist < 8) /* a//b */
            used += (size_t)snprintf(out + used, size - used, "/");
        used += (size_t)snprintf(out + used, size - used, "%s%s", name, i + 1 < depth ? "/" : "");
    }
    uint32_t tail = below(100);
    if (tail < 3)
        snprintf(out + used, size - used, "/");
    else if (tail < 5)
        snprintf(out + used, size - used, "/.");
    else if (tail == 5) /* a name longer than NAME_MAX; built when it is used */
        snprintf(out + used, size - used, "/LONG");
}
static const int open_flags[] = {
    O_RDONLY,
    O_RDONLY,
    O_WRONLY,
    O_RDWR,
    O_RDWR,
    O_RDWR | O_CREAT,
    O_RDWR | O_CREAT,
    O_RDWR | O_CREAT,
    O_WRONLY | O_CREAT,
    O_RDWR | O_CREAT | O_EXCL,
    O_WRONLY | O_CREAT | O_EXCL,
    O_RDWR | O_CREAT | O_TRUNC,
    O_WRONLY | O_TRUNC,
    O_RDWR | O_TRUNC,
    O_WRONLY | O_APPEND,
    O_RDWR | O_APPEND | O_CREAT,
    O_RDONLY | O_NOFOLLOW,
    O_RDONLY | O_DIRECTORY,
    O_RDONLY | O_TRUNC,
    O_WRONLY | O_CREAT | O_TRUNC | O_APPEND,
};
static const mode_t modes[] = {0644, 0600, 0755, 0700, 0444, 0000, 0666, 0777,
                               0640, 0750, 0711, 0200, 0500, 0070, 0007, 04755, 02775, 06777};
static uint32_t pick_length(void)
{
    uint32_t r = below(100);
    return r < 5 ? 0 : r < 70 ? 1 + below(512) : r < 95 ? 1 + below(8192) : 1 + below(200000);
}
static int64_t pick_offset(void)
{
    uint32_t r = below(100);
    return r < 20 ? 0 : r < 70 ? below(4096) : r < 95 ? below(70000) : below(300000);
}
static void generate(uint64_t seed, int count)
{
    int total = 0;
    for (int k = 0; k < KINDS; k++)
        total += weight[k];
    state = seed * 0x9E3779B97F4A7C15ull + 0x1234567ull;
    if (!state)
        state = 1;
    for (int i = 0; i < 8; i++)
        rnd();
    for (int i = 0; i < count; i++) {
        struct op *o = &ops[i];
        memset(o, 0, sizeof(*o));
        int pick = (int)below((uint32_t)total), k = 0;
        while (pick >= weight[k])
            pick -= weight[k++];
        o->kind = (uint8_t)k;
        o->user = below(7) == 0;
        o->slot = (uint8_t)below(SLOTS);
        o->slot2 = (uint8_t)below(SLOTS);
        o->flags = open_flags[below(sizeof(open_flags) / sizeof(*open_flags))];
        o->mode = modes[below(sizeof(modes) / sizeof(*modes))];
        o->whence = (int)below(3);
        o->offset = pick_offset();
        o->length = pick_length();
        o->data = rnd();
        make_path(o->path, sizeof(o->path));
        if (k == SYMLINK) { /* the target stays inside the tree: sibling names only */
            uint32_t r = below(10);
            snprintf(o->path2, sizeof(o->path2), r < 6 ? "%s" : r < 8 ? "%s/%s" : r < 9 ? "." : "%s/",
                     names[below(5)], names[below(5)]);
        } else
            make_path(o->path2, sizeof(o->path2));
        if (k == ACCESS)
            o->flags = (int)below(8); /* F_OK is 0; otherwise a mix of R, W and X */
    }
}

/* ---- running one operation on one side ---- */
static uint64_t hash(const void *data, size_t n)
{
    const unsigned char *p = data;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static void fill(char *out, size_t n, uint32_t seed)
{
    uint32_t x = seed | 1;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        out[i] = (char)(x >> 24);
    }
}
static void full_path(char *out, size_t size, const struct side *s, const char *relative)
{
    size_t n = strlen(relative);
    if (n >= 4 && !strcmp(relative + n - 4, "LONG")) {
        int used = snprintf(out, size, "%s/%.*s", s->root, (int)(n - 4), relative);
        memset(out + used, 'x', 600);
        out[used + 600] = 0;
    } else
        snprintf(out, size, "%s/%s", s->root, relative);
}
static char type_of(mode_t m)
{
    return S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISREG(m) ? '-' : '?';
}
static void describe_stat(char *text, size_t size, int ret, const struct stat *st, int with_links)
{
    if (ret)
        snprintf(text, size, "-1 errno %d", errno);
    else if (S_ISDIR(st->st_mode))
        snprintf(text, size, "0 d mode %04o uid %d", (unsigned)(st->st_mode & 07777),
                 (int)st->st_uid);
    else if (with_links)
        snprintf(text, size, "0 %c mode %04o uid %d size %lld links %d", type_of(st->st_mode),
                 (unsigned)(st->st_mode & 07777), (int)st->st_uid, (long long)st->st_size,
                 (int)st->st_nlink);
    else
        snprintf(text, size, "0 %c mode %04o uid %d size %lld", type_of(st->st_mode),
                 (unsigned)(st->st_mode & 07777), (int)st->st_uid, (long long)st->st_size);
}
static int by_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}
/* Sorted names of a directory, without "." and ".." and hidden names. */
static int list(const char *path, char ***out)
{
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int n = 0, room = 16;
    char **all = malloc((size_t)room * sizeof(*all));
    struct dirent *e;
    CHECK(all);
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") ||
            !strncmp(e->d_name, HIDDEN, sizeof(HIDDEN) - 1))
            continue;
        if (n == room)
            CHECK((all = realloc(all, (size_t)(room *= 2) * sizeof(*all))));
        CHECK((all[n++] = strdup(e->d_name)));
    }
    closedir(d);
    qsort(all, (size_t)n, sizeof(*all), by_name);
    *out = all;
    return n;
}
static void free_list(char **all, int n)
{
    for (int i = 0; i < n; i++)
        free(all[i]);
    free(all);
}
static void become(int user)
{
    if (user)
        CHECK(!setegid(USER) && !seteuid(USER));
}
static void restore(int user)
{
    int saved = errno;
    if (user)
        CHECK(!seteuid(0) && !setegid(0));
    errno = saved;
}
/* Runs O on side S (WHICH picks the scratch buffer) and writes what the
 * caller could observe into TEXT. Returns 1 if the call succeeded. */
static int run_op(const struct op *o, struct side *s, int which, char *text, size_t size)
{
    char path[1400], path2[1400], *bytes = buffer[which];
    struct stat st;
    int fd = s->fd[o->slot], ok = 0;
    long long r;
    full_path(path, sizeof(path), s, o->path);
    full_path(path2, sizeof(path2), s, o->path2);
    if (o->kind <= FCHMOD && o->kind != OPEN && fd < 0) {
        snprintf(text, size, "skipped: slot %d is empty", o->slot);
        return 0;
    }
    errno = 0;
    become(o->user);
    switch (o->kind) {
    case OPEN:
        if (fd >= 0)
            close(fd);
        errno = 0;
        s->fd[o->slot] = fd = open(path, o->flags, o->mode);
        ok = fd >= 0;
        snprintf(text, size, ok ? "a descriptor" : "-1 errno %d", errno);
        break;
    case CLOSE:
        r = close(fd);
        s->fd[o->slot] = -1;
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case WRITE:
    case PWRITE:
        fill(bytes, o->length, o->data);
        r = o->kind == WRITE ? write(fd, bytes, o->length) : pwrite(fd, bytes, o->length, o->offset);
        ok = r >= 0;
        snprintf(text, size, "%lld errno %d", r, ok ? 0 : errno);
        break;
    case READ:
    case PREAD:
        r = o->kind == READ ? read(fd, bytes, o->length) : pread(fd, bytes, o->length, o->offset);
        ok = r >= 0;
        if (ok)
            snprintf(text, size, "%lld bytes, hash %016llx", r,
                     (unsigned long long)hash(bytes, (size_t)r));
        else
            snprintf(text, size, "-1 errno %d", errno);
        break;
    case LSEEK:
        r = lseek(fd, o->offset, o->whence == 0 ? SEEK_SET : o->whence == 1 ? SEEK_CUR : SEEK_END);
        ok = r >= 0;
        snprintf(text, size, "%lld errno %d", r, ok ? 0 : errno);
        break;
    case FTRUNCATE:
        r = ftruncate(fd, o->offset);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case FSTAT:
        r = fstat(fd, &st);
        ok = !r;
        describe_stat(text, size, (int)r, &st, 0);
        break;
    case FSYNC:
        r = fsync(fd);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case DUP:
        if (o->slot2 == o->slot) {
            snprintf(text, size, "skipped: same slot");
            break;
        }
        if (s->fd[o->slot2] >= 0)
            close(s->fd[o->slot2]);
        errno = 0;
        s->fd[o->slot2] = dup(fd);
        ok = s->fd[o->slot2] >= 0;
        snprintf(text, size, ok ? "a descriptor" : "-1 errno %d", errno);
        break;
    case FCHMOD:
        r = fchmod(fd, o->mode);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case MKDIR:
        r = mkdir(path, o->mode);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case RMDIR:
        r = rmdir(path);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case UNLINK:
        r = unlink(path);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case RENAME:
        r = rename(path, path2);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case STAT:
    case LSTAT:
        r = o->kind == STAT ? stat(path, &st) : lstat(path, &st);
        ok = !r;
        describe_stat(text, size, (int)r, &st, 1);
        break;
    case TRUNCATE:
        r = truncate(path, o->offset);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case CHMOD:
        r = chmod(path, o->mode);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case CHOWN:
        r = chown(path, o->data & 1 ? USER : 0, o->data & 2 ? USER : 0);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case SYMLINK:
        r = symlink(o->path2, path);
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case READLINK:
        r = readlink(path, bytes, 255);
        ok = r >= 0;
        if (ok)
            snprintf(text, size, "%lld \"%.*s\"", r, (int)r, bytes);
        else
            snprintf(text, size, "-1 errno %d", errno);
        break;
    case READDIR: {
        char **all;
        int n = list(path, &all);
        ok = n >= 0;
        if (!ok) {
            snprintf(text, size, "-1 errno %d", errno);
            break;
        }
        size_t used = (size_t)snprintf(text, size, "%d:", n);
        for (int i = 0; i < n && used + 8 < size; i++)
            used += (size_t)snprintf(text + used, size - used, " %.6s", all[i]);
        free_list(all, n);
        break;
    }
    case ACCESS:
        r = access(path, (o->flags & 1 ? R_OK : 0) | (o->flags & 2 ? W_OK : 0) |
                             (o->flags & 4 ? X_OK : 0));
        ok = !r;
        snprintf(text, size, "%lld errno %d", r, errno);
        break;
    case UTIMENS: {
        struct timespec times[2] = {{1000000000 + (time_t)(o->data & 0xffffff), 0},
                                    {1100000000 + (time_t)(o->data >> 8), 0}};
        r = utimensat(AT_FDCWD, path, times, 0);
        ok = !r;
        if (ok && !stat(path, &st))
            snprintf(text, size, "0, modified time then %lld", (long long)st.st_mtime);
        else
            snprintf(text, size, "%lld errno %d", r, errno);
        break;
    }
    }
    restore(o->user);
    return ok;
}
static void print_op(const struct op *o)
{
    const char *who = o->user ? "user 1000" : "root";
    switch (o->kind) {
    case OPEN:
        printf("open(\"%s\", 0%o, %04o) into slot %d as %s", o->path, (unsigned)o->flags,
               (unsigned)o->mode, o->slot, who);
        break;
    case WRITE:
    case READ:
        printf("%s(slot %d, %u bytes)", kind_name[o->kind], o->slot, o->length);
        break;
    case PWRITE:
    case PREAD:
        printf("%s(slot %d, %u bytes, offset %lld)", kind_name[o->kind], o->slot, o->length,
               (long long)o->offset);
        break;
    case LSEEK:
        printf("lseek(slot %d, %lld, %s)", o->slot, (long long)o->offset,
               o->whence == 0 ? "SEEK_SET" : o->whence == 1 ? "SEEK_CUR" : "SEEK_END");
        break;
    case FTRUNCATE:
        printf("ftruncate(slot %d, %lld)", o->slot, (long long)o->offset);
        break;
    case DUP:
        printf("dup(slot %d) into slot %d", o->slot, o->slot2);
        break;
    case FCHMOD:
        printf("fchmod(slot %d, %04o) as %s", o->slot, (unsigned)o->mode, who);
        break;
    case CLOSE:
    case FSTAT:
    case FSYNC:
        printf("%s(slot %d)", kind_name[o->kind], o->slot);
        break;
    case MKDIR:
    case CHMOD:
        printf("%s(\"%s\", %04o) as %s", kind_name[o->kind], o->path, (unsigned)o->mode, who);
        break;
    case RENAME:
        printf("rename(\"%s\", \"%s\") as %s", o->path, o->path2, who);
        break;
    case SYMLINK:
        printf("symlink(target \"%s\", at \"%s\") as %s", o->path2, o->path, who);
        break;
    case TRUNCATE:
        printf("truncate(\"%s\", %lld) as %s", o->path, (long long)o->offset, who);
        break;
    case CHOWN:
        printf("chown(\"%s\", %d, %d) as %s", o->path, o->data & 1 ? USER : 0,
               o->data & 2 ? USER : 0, who);
        break;
    case ACCESS:
        printf("access(\"%s\", %s%s%s%s) as %s", o->path, o->flags & 7 ? "" : "F_OK",
               o->flags & 1 ? "R" : "", o->flags & 2 ? "W" : "", o->flags & 4 ? "X" : "", who);
        break;
    default:
        printf("%s(\"%s\") as %s", kind_name[o->kind], o->path, who);
    }
}

/* ---- whole-tree comparison ---- */
static int same_file(const char *a, const char *b)
{
    int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY), same = fa >= 0 && fb >= 0;
    while (same) {
        ssize_t na = read(fa, buffer[0], BIG), nb = read(fb, buffer[1], BIG);
        same = na == nb && na >= 0 && !memcmp(buffer[0], buffer[1], (size_t)(na > 0 ? na : 0));
        if (na <= 0)
            break;
    }
    if (fa >= 0)
        close(fa);
    if (fb >= 0)
        close(fb);
    return same;
}
/* Returns 0 and fills WHY when the two trees differ under RELATIVE. */
static int same_tree(const char *relative, char *why, size_t size)
{
    char a[1100], b[1100], child[512];
    char **la = NULL, **lb = NULL;
    snprintf(a, sizeof(a), "%s%s", native_side.root, relative);
    snprintf(b, sizeof(b), "%s%s", mount_side.root, relative);
    int na = list(a, &la), nb = list(b, &lb), same = na == nb && na >= 0;
    if (!same)
        snprintf(why, size, "%s: %d names natively, %d through the mount", relative, na, nb);
    for (int i = 0; same && i < na; i++) {
        struct stat sa, sb;
        char ta[256], tb[256];
        if (strcmp(la[i], lb[i])) {
            snprintf(why, size, "%s: name \"%s\" natively, \"%s\" through the mount", relative,
                     la[i], lb[i]);
            same = 0;
            break;
        }
        snprintf(child, sizeof(child), "%s/%s", relative, la[i]);
        snprintf(a, sizeof(a), "%s%s", native_side.root, child);
        snprintf(b, sizeof(b), "%s%s", mount_side.root, child);
        int ra = lstat(a, &sa), rb = lstat(b, &sb);
        describe_stat(ta, sizeof(ta), ra, &sa, 1);
        describe_stat(tb, sizeof(tb), rb, &sb, 1);
        if (ra || rb || strcmp(ta, tb)) {
            snprintf(why, size, "%s: natively [%s], through the mount [%s]", child, ta, tb);
            same = 0;
        } else if (S_ISREG(sa.st_mode) && !same_file(a, b)) {
            snprintf(why, size, "%s: contents differ", child);
            same = 0;
        } else if (S_ISLNK(sa.st_mode)) {
            ssize_t xa = readlink(a, ta, sizeof(ta) - 1), xb = readlink(b, tb, sizeof(tb) - 1);
            if (xa != xb || xa < 0 || memcmp(ta, tb, (size_t)xa)) {
                snprintf(why, size, "%s: link targets differ", child);
                same = 0;
            }
        } else if (S_ISDIR(sa.st_mode))
            same = same_tree(child, why, size);
    }
    if (na >= 0)
        free_list(la, na);
    if (nb >= 0)
        free_list(lb, nb);
    return same;
}
static void empty(const char *path, int keep)
{
    DIR *d = opendir(path);
    struct dirent *e;
    if (d) {
        while ((e = readdir(d))) {
            char child[1100];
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
static void reset(void)
{
    for (int i = 0; i < SLOTS; i++) {
        if (native_side.fd[i] >= 0)
            close(native_side.fd[i]);
        if (mount_side.fd[i] >= 0)
            close(mount_side.fd[i]);
        native_side.fd[i] = mount_side.fd[i] = -1;
    }
    empty(native_side.root, 1);
    empty(mount_side.root, 1); /* through the mount, so QFuse sees every removal */
    CHECK(!chmod(native_side.root, 0777) && !chmod(mount_side.root, 0777));
    CHECK(!chown(native_side.root, 0, 0) && !chown(mount_side.root, 0, 0));
}
/* The documented behaviours: see the comment at the top. With DIRECTORIES,
 * only handles to removed directories are closed. */
static void close_removed(int directories)
{
    for (int i = 0; i < SLOTS; i++) {
        struct stat st;
        if (native_side.fd[i] >= 0 && !fstat(native_side.fd[i], &st) && !st.st_nlink &&
            (!directories || S_ISDIR(st.st_mode))) {
            close(native_side.fd[i]);
            close(mount_side.fd[i]);
            native_side.fd[i] = mount_side.fd[i] = -1;
        }
    }
}

/* The one place an errno is not compared exactly: a rename, rmdir or unlink
 * by user 1000 that both refuse, each for a reason that does apply. Which of
 * "no permission" (EACCES, EPERM) and "not empty" is named first depends on
 * the order of checks inside QNX's filesystem, which QFuse matches in the
 * cases test_parity.c lists and not in every combination. */
static int refusal(const char *text)
{
    const char *e = strstr(text, "-1 errno ");
    int n = e ? atoi(e + 9) : 0;
    return n == EACCES || n == EPERM || n == ENOTEMPTY;
}
static int refused_both(const struct op *o, const char *native, const char *mount)
{
    return o->user && (o->kind == RENAME || o->kind == RMDIR || o->kind == UNLINK) &&
           refusal(native) && refusal(mount);
}

/* ---- running a list ---- */
struct outcome {
    int at;            /* index into the list of the first difference, or -1 */
    char native[400], mount[400];
};
/* Runs ops[order[0..count)]. With SHOW, prints every step. With COUNT_THEM,
 * adds to the totals. */
static struct outcome run_list(const int *order, int count, int show, int count_them)
{
    struct outcome out = {.at = -1};
    reset();
    for (int i = 0; i < count; i++) {
        const struct op *o = &ops[order[i]];
        if (o->kind == RMDIR || o->kind == RENAME)
            close_removed(0);
        if (o->kind == CHOWN && o->user) { /* the documented difference: see the top */
            char target[1400];
            struct stat st;
            full_path(target, sizeof(target), &native_side, o->path);
            if (!stat(target, &st) && st.st_uid != USER) {
                if (show) {
                    printf("  %3d  ", i + 1);
                    print_op(o);
                    printf("  ->  skipped: not the owner\n");
                }
                continue;
            }
        }
        int ok = run_op(o, &native_side, 0, out.native, sizeof(out.native));
        run_op(o, &mount_side, 1, out.mount, sizeof(out.mount));
        int differs = strcmp(out.native, out.mount) != 0;
        if (differs && refused_both(o, out.native, out.mount)) {
            differs = 0;
            other_reason += (unsigned)count_them;
        }
        if (count_them && !strncmp(out.native, "skipped", 7))
            skipped++;
        else if (count_them) {
            total_ops++;
            calls[o->kind]++;
            succeeded[o->kind] += (unsigned)ok;
            const char *e = strstr(out.native, "errno ");
            if (e && !ok)
                errno_seen[atoi(e + 6) & 255] = 1;
        }
        if (show) {
            printf("  %3d  ", i + 1);
            print_op(o);
            if (differs)
                printf("\n         natively:          %s\n         through the mount: %s\n",
                       out.native, out.mount);
            else
                printf("  ->  %s\n", out.native);
        }
        if (differs) {
            out.at = i;
            return out;
        }
        if (ok && (o->kind == RMDIR || o->kind == RENAME))
            close_removed(1);
        /* While reducing, compare the trees often, so that a difference only
         * the comparison can see is pinned to the step that caused it. */
        if ((i + 1) % (count_them ? 250 : 10) == 0 || i + 1 == count) {
            char why[400];
            tree_checks += (unsigned)count_them;
            if (!same_tree("", why, sizeof(why))) {
                snprintf(out.native, sizeof(out.native), "the trees differ after this step");
                snprintf(out.mount, sizeof(out.mount), "%s", why);
                if (show)
                    printf("       the trees differ after step %d: %s\n", i + 1, why);
                out.at = i;
                return out;
            }
        }
    }
    return out;
}
/* Removes operations while a difference remains. Returns the new length. */
static int reduce(int *order, int count)
{
    static int trial[MAX_OPS];
    int runs = 0;
    for (int chunk = count / 2; chunk >= 1 && runs < 600;) {
        int removed_any = 0;
        for (int start = 0; start < count && runs < 600;) {
            int n = 0;
            for (int i = 0; i < count; i++)
                if (i < start || i >= start + chunk)
                    trial[n++] = order[i];
            struct outcome o = n ? run_list(trial, n, 0, 0) : (struct outcome){.at = -1};
            runs++;
            if (o.at >= 0) {
                count = o.at + 1;
                memcpy(order, trial, (size_t)count * sizeof(*order));
                removed_any = 1;
            } else
                start += chunk;
        }
        if (chunk == 1 && !removed_any)
            break;
        if (chunk > 1)
            chunk /= 2;
    }
    return count;
}

/* ---- the mount ---- */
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
    for (int i = 0; i < SLOTS; i++) {
        if (native_side.fd[i] >= 0)
            close(native_side.fd[i]);
        if (mount_side.fd[i] >= 0)
            close(mount_side.fd[i]);
    }
    stop_server();
    if (!strncmp(base, "/data/qfuse-random.", 19) && !strchr(base, 'X'))
        empty(base, 0);
}
static void interrupted(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    _exit(124);
}
static void start_server(void)
{
    char probe[700];
    struct stat st;
    snprintf(probe, sizeof(probe), "%s", mount_side.root);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0)
            dup2(quiet, STDERR_FILENO);
        if (getenv("QFUSE_RANDOM_TRACE")) { /* for debugging: the server's message trace */
            int trace = open(getenv("QFUSE_RANDOM_TRACE"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            setenv("QFUSE_TRACE", "1", 1);
            dup2(trace, STDERR_FILENO);
        }
        execl(faulty ? "/data/qfuse/qfuse-faulty" : "/data/qfuse/qfuse-passthrough", "passthrough",
              "-f", "-o", "allow_other", MOUNT, NULL);
        _exit(127);
    }
    for (int i = 0; i < 100; i++) {
        if (!stat(probe, &st))
            return;
        CHECK(waitpid(server, NULL, WNOHANG) != server);
        nap(100);
    }
    CHECK(!"the passthrough mount did not appear");
}
int main(int argc, char **argv)
{
    static int order[MAX_OPS];
    unsigned long long first = 1, seeds = 20, differing = 0;
    int count = 2000;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--faulty"))
            faulty = 1;
        else if (!strcmp(argv[i], "--survey"))
            survey = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--seed"))
            first = strtoull(argv[++i], NULL, 10);
        else if (i + 1 < argc && !strcmp(argv[i], "--seeds"))
            seeds = strtoull(argv[++i], NULL, 10);
        else if (i + 1 < argc && !strcmp(argv[i], "--ops"))
            count = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: test-random-ops [--seed N] [--seeds N] [--ops N] [--survey] [--faulty]\n");
            return 2;
        }
    }
    if (count < 1 || count > MAX_OPS || !seeds)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, interrupted);
    signal(SIGTERM, interrupted);
    umask(022);
    for (int i = 0; i < SLOTS; i++)
        native_side.fd[i] = mount_side.fd[i] = -1;
    CHECK(mkdtemp(base));
    atexit(cleanup);
    CHECK(!chmod(base, 0755));
    snprintf(native_side.root, sizeof(native_side.root), "%s/native", base);
    snprintf(mount_side.root, sizeof(mount_side.root), "%s/mounted", base);
    CHECK(!mkdir(native_side.root, 0777) && !mkdir(mount_side.root, 0777));
    snprintf(mount_side.root, sizeof(mount_side.root), MOUNT "%s/mounted", base);
    start_server();

    time_t began = time(NULL);
    for (unsigned long long seed = first; seed < first + seeds; seed++) {
        generate(seed, count);
        for (int i = 0; i < count; i++)
            order[i] = i;
        struct outcome o = run_list(order, count, 0, 1);
        if (o.at < 0)
            continue;
        if (survey) { /* each new kind of difference is reduced and shown once */
            static char seen[64][900];
            static int kinds_seen;
            char signature[900];
            int known = 0;
            snprintf(signature, sizeof(signature), "%s: natively [%s], through the mount [%s]",
                     kind_name[ops[order[o.at]].kind], o.native, o.mount);
            for (int i = 0; i < kinds_seen; i++)
                known |= !strcmp(seen[i], signature);
            printf("SURVEY seed %llu step %d %s\n", seed, o.at + 1, signature);
            differing++;
            if (!known && kinds_seen < 64) {
                strcpy(seen[kinds_seen++], signature);
                int n = reduce(order, o.at + 1);
                run_list(order, n, 1, 0);
            }
            continue;
        }
        printf("INFO seed %llu: difference at operation %d of %d\n", seed, o.at + 1, count);
        int n = reduce(order, o.at + 1);
        printf("INFO reduced from %d operations to %d:\n", o.at + 1, n);
        o = run_list(order, n, 1, 0);
        if (faulty) {
            int found = o.at >= 0 && n <= 6;
            printf("%s the planted truncate fault is reported and reduced to %d operations\n",
                   found ? "PASS" : "FAIL", n);
            return found ? 0 : 1;
        }
        printf("FAIL seed %llu: the mount and the native filesystem differ (rerun with --seed %llu "
               "--seeds 1 --ops %d)\n",
               seed, seed, count);
        return 1;
    }
    if (faulty) {
        printf("FAIL the planted truncate fault was not noticed in %llu operations\n", total_ops);
        return 1;
    }
    for (int k = 0; k < KINDS; k++)
        printf("INFO %-9s %8llu calls, %8llu succeeded\n", kind_name[k], calls[k], succeeded[k]);
    printf("INFO errno values returned by both:");
    for (int e = 1; e < 256; e++)
        if (errno_seen[e])
            printf(" %d", e);
    printf("\nINFO %llu whole-tree comparisons, %lld seconds; %llu generated operations were not "
           "run because their descriptor slot was empty\n",
           tree_checks, (long long)(time(NULL) - began), skipped);
    printf("INFO %llu times both refused a rename, rmdir or unlink by user 1000 but named a "
           "different reason\n",
           other_reason);
    if (survey) {
        printf("INFO survey of %llu seeds: %llu differed\n", seeds, differing);
        return differing ? 1 : 0;
    }
    printf("PASS %llu random operations over %llu seeds (%llu to %llu) gave the same results "
           "natively and through the mount\n",
           total_ops, seeds, first, first + seeds - 1);
    return 0;
}
