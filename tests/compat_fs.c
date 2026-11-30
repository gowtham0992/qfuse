/* SPDX-License-Identifier: MIT
 * Test filesystem for behaviour that Linux FUSE filesystems rely on and that a
 * reimplementation can get wrong. It records what it was given:
 *   - the connection information passed to init;
 *   - whether readdir was asked for attributes (FUSE_READDIR_PLUS), and it
 *     only supplies them when asked, as upstream examples do;
 *   - the largest single read and write callback.
 * It has no create callback: files are made with mknod and then opened, the
 * fallback the Linux kernel uses. /generated reports size 0 and sets
 * direct_io, like a procfs-style file. QFUSE_COMPAT_RELEASE_MS makes every
 * release take that long; QFUSE_COMPAT_CREATE adds a create callback;
 * QFUSE_COMPAT_INIT makes init lower the transfer sizes and decline
 * attributes with readdir. The record, including the last rename target and
 * the number of truncate callbacks, is readable as /report.
 */
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define ENTRIES 32
#define BYTES (1024 * 1024)
#define REPORT_FH 1000
#define GENERATED_FH 1001
#define GENERATED_BYTES 1000
struct entry {
    int used, directory;
    size_t size;
    char path[200];
    char *data;
};
static struct entry entries[ENTRIES];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct fuse_conn_info seen;
static unsigned plus_asked, plain_asked, creates, mknods, truncates;
/* fsync with datasync set, without, and fsyncdir calls. */
static unsigned data_syncs, full_syncs, directory_syncs;
static char renamed_to[200] = "-";
static int small_transfers;
static size_t largest_read, largest_write;
static long release_ms;

static struct entry *find(const char *path)
{
    for (int i = 0; i < ENTRIES; i++)
        if (entries[i].used && !strcmp(entries[i].path, path))
            return &entries[i];
    return NULL;
}
/* Is path directly inside directory? */
static const char *child_name(const char *directory, const char *path)
{
    size_t stem = strlen(directory);
    if (stem == 1)
        stem = 0;
    if (strncmp(path, directory, stem) || path[stem] != '/' || !path[stem + 1] ||
        strchr(path + stem + 1, '/'))
        return NULL;
    return path + stem + 1;
}
static void *start(struct fuse_conn_info *conn, struct fuse_config *config)
{
    (void)config;
    seen = *conn;
    /* With QFUSE_COMPAT_INIT the filesystem asks for smaller transfers and
     * declines attributes with readdir, as init is allowed to. */
    if (small_transfers) {
        conn->max_write = 16384;
        conn->max_read = 16384;
        conn->want &= ~FUSE_CAP_READDIRPLUS;
    }
    return NULL;
}
static void fill_stat(const struct entry *e, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_nlink = e->directory ? 2 : 1;
    st->st_mode = e->directory ? S_IFDIR | 0755 : S_IFREG | 0644;
    st->st_size = (off_t)e->size;
    st->st_ino = (ino_t)(e - entries) + 10;
}
static int attributes(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    (void)fi;
    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_nlink = 1;
    if (!strcmp(path, "/")) {
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
        return 0;
    }
    if (!strcmp(path, "/report")) {
        st->st_mode = S_IFREG | 0444;
        st->st_size = 900;
        return 0;
    }
    if (!strcmp(path, "/generated")) {
        st->st_mode = S_IFREG | 0444; /* Size 0: the content exists only when read. */
        return 0;
    }
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    if (e)
        fill_stat(e, st);
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int list(const char *path, void *buffer, fuse_fill_dir_t fill, off_t offset,
                struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    int plus = (flags & FUSE_READDIR_PLUS) != 0;
    pthread_mutex_lock(&lock);
    if (strcmp(path, "/") && !(find(path) && find(path)->directory)) {
        pthread_mutex_unlock(&lock);
        return -ENOENT;
    }
    plus_asked += plus;
    plain_asked += !plus;
    fill(buffer, ".", NULL, 0, 0);
    fill(buffer, "..", NULL, 0, 0);
    if (!strcmp(path, "/")) {
        fill(buffer, "report", NULL, 0, 0);
        fill(buffer, "generated", NULL, 0, 0);
    }
    for (int i = 0; i < ENTRIES; i++) {
        const char *name = entries[i].used ? child_name(path, entries[i].path) : NULL;
        if (!name)
            continue;
        struct stat st;
        fill_stat(&entries[i], &st);
        fill(buffer, name, plus ? &st : NULL, 0, plus ? FUSE_FILL_DIR_PLUS : 0);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
static int add(const char *path, int directory)
{
    if (strlen(path) >= sizeof(entries[0].path))
        return -ENAMETOOLONG;
    pthread_mutex_lock(&lock);
    int result = find(path) ? -EEXIST : -ENOSPC;
    for (int i = 0; result == -ENOSPC && i < ENTRIES; i++)
        if (!entries[i].used) {
            char *data = directory ? NULL : calloc(1, BYTES);
            if (!directory && !data) {
                result = -ENOMEM;
                break;
            }
            memset(&entries[i], 0, sizeof(entries[i]));
            entries[i].used = 1;
            entries[i].directory = directory;
            entries[i].data = data;
            strcpy(entries[i].path, path);
            result = 0;
        }
    pthread_mutex_unlock(&lock);
    return result;
}
static int make_node(const char *path, mode_t mode, dev_t device)
{
    (void)device;
    if (!S_ISREG(mode))
        return -EPERM;
    mknods++;
    return add(path, 0);
}
static int make_directory(const char *path, mode_t mode)
{
    (void)mode;
    return add(path, 1);
}
static int open_file(const char *path, struct fuse_file_info *fi)
{
    if (!strcmp(path, "/report")) {
        fi->fh = REPORT_FH;
        return 0;
    }
    if (!strcmp(path, "/generated")) {
        fi->fh = GENERATED_FH;
        fi->direct_io = 1;
        return 0;
    }
    /* The kernel never passes these to open; QFuse must not either. */
    if (fi->flags & (O_CREAT | O_EXCL | O_TRUNC))
        creates++;
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    if (e && !e->directory)
        fi->fh = (uint64_t)(e - entries);
    pthread_mutex_unlock(&lock);
    return !e ? -ENOENT : e->directory ? -EISDIR : 0;
}
/* Only offered when QFUSE_COMPAT_CREATE is set, for checks that are not about
 * the mknod fallback. */
static int create_file(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)mode;
    int result = add(path, 0);
    fi->flags &= ~(O_CREAT | O_EXCL);
    return result ? result : open_file(path, fi);
}
static int release_file(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    if (fi->fh < ENTRIES && release_ms) {
        struct timespec pause = {release_ms / 1000, (release_ms % 1000) * 1000000L};
        nanosleep(&pause, NULL);
    }
    return 0;
}
static int read_file(const char *path, char *out, size_t size, off_t offset,
                     struct fuse_file_info *fi)
{
    (void)path;
    char text[900];
    pthread_mutex_lock(&lock);
    const char *from;
    size_t have;
    if (fi->fh == REPORT_FH) {
        have = (size_t)snprintf(text, sizeof(text),
                                "proto_major=%u\nproto_minor=%u\nmax_write=%u\nmax_read=%u\n"
                                "capable=%u\nreaddir_plus_asked=%u\nreaddir_plain_asked=%u\n"
                                "largest_read=%zu\nlargest_write=%zu\nmknods=%u\n"
                                "create_flags_at_open=%u\ntruncates=%u\nrenamed_to=%s\n"
                                "data_syncs=%u\nfull_syncs=%u\ndirectory_syncs=%u\n",
                                seen.proto_major, seen.proto_minor, seen.max_write, seen.max_read,
                                seen.capable, plus_asked, plain_asked, largest_read,
                                largest_write, mknods, creates, truncates, renamed_to, data_syncs,
                                full_syncs, directory_syncs);
        from = text;
    } else if (fi->fh == GENERATED_FH) {
        static char generated[GENERATED_BYTES];
        for (int i = 0; i < GENERATED_BYTES; i++)
            generated[i] = (char)('a' + i % 26);
        have = GENERATED_BYTES;
        from = generated;
    } else {
        if (size > largest_read)
            largest_read = size;
        have = entries[fi->fh].size;
        from = entries[fi->fh].data;
    }
    size_t n = (size_t)offset >= have ? 0 : have - (size_t)offset;
    if (n > size)
        n = size;
    memcpy(out, from + offset, n);
    pthread_mutex_unlock(&lock);
    return (int)n;
}
static int write_file(const char *path, const char *in, size_t size, off_t offset,
                      struct fuse_file_info *fi)
{
    (void)path;
    if (fi->fh >= ENTRIES)
        return -EACCES;
    if ((size_t)offset + size > BYTES)
        return -EFBIG;
    pthread_mutex_lock(&lock);
    if (size > largest_write)
        largest_write = size;
    struct entry *e = &entries[fi->fh];
    memcpy(e->data + offset, in, size);
    if ((size_t)offset + size > e->size)
        e->size = (size_t)offset + size;
    pthread_mutex_unlock(&lock);
    return (int)size;
}
static int truncate_file(const char *path, off_t size, struct fuse_file_info *fi)
{
    (void)fi;
    if (size < 0 || size > BYTES)
        return -EFBIG;
    pthread_mutex_lock(&lock);
    truncates++;
    struct entry *e = find(path);
    if (e && !e->directory) {
        if ((size_t)size > e->size)
            memset(e->data + e->size, 0, (size_t)size - e->size);
        e->size = (size_t)size;
    }
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int sync_file(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path;
    (void)fi;
    pthread_mutex_lock(&lock);
    if (datasync)
        data_syncs++;
    else
        full_syncs++;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int sync_directory(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path;
    (void)datasync;
    (void)fi;
    pthread_mutex_lock(&lock);
    directory_syncs++;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int remove_entry(const char *path, int directory)
{
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    int result = !e ? -ENOENT : e->directory != directory ? (directory ? -ENOTDIR : -EISDIR) : 0;
    for (int i = 0; !result && directory && i < ENTRIES; i++)
        if (entries[i].used && child_name(path, entries[i].path))
            result = -ENOTEMPTY;
    if (!result) {
        free(e->data);
        e->used = 0;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int remove_file(const char *path)
{
    return remove_entry(path, 0);
}
static int remove_directory(const char *path)
{
    return remove_entry(path, 1);
}
static int rename_file(const char *from, const char *to, unsigned flags)
{
    if (flags || strlen(to) >= sizeof(entries[0].path))
        return -EINVAL;
    pthread_mutex_lock(&lock);
    struct entry *source = find(from), *target = find(to);
    if (source && target && target != source) {
        free(target->data);
        target->used = 0;
    }
    if (source) {
        strcpy(source->path, to);
        strcpy(renamed_to, to);
    }
    pthread_mutex_unlock(&lock);
    return source ? 0 : -ENOENT;
}
int main(int argc, char **argv)
{
    const char *delay = getenv("QFUSE_COMPAT_RELEASE_MS");
    release_ms = delay ? atol(delay) : 0;
    struct fuse_operations ops = {.init = start,
                                  .getattr = attributes,
                                  .readdir = list,
                                  .mknod = make_node,
                                  .mkdir = make_directory,
                                  .open = open_file,
                                  .release = release_file,
                                  .read = read_file,
                                  .write = write_file,
                                  .truncate = truncate_file,
                                  .unlink = remove_file,
                                  .rmdir = remove_directory,
                                  .rename = rename_file,
                                  .fsync = sync_file,
                                  .fsyncdir = sync_directory};
    if (getenv("QFUSE_COMPAT_CREATE"))
        ops.create = create_file;
    small_transfers = getenv("QFUSE_COMPAT_INIT") != NULL;
    return fuse_main(argc, argv, &ops, NULL);
}
