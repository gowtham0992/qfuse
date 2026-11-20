/* SPDX-License-Identifier: MIT
 * Test filesystem: a small in-memory directory that counts how often it was
 * asked to remove or replace a file whose handle it had not yet been told to
 * release. libfuse never does that, and real filesystems depend on it. The
 * count is readable as /violations. QFUSE_ORDER_RELEASE_MS makes every release
 * callback take that long, which widens the window after a client's close.
 */
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define FILES 64
#define BYTES 4096
struct entry {
    int used;
    unsigned handles;
    size_t size;
    char name[200];
    char data[BYTES];
};
static struct entry files[FILES];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned violations;
static long release_ms;
static struct entry *find(const char *path)
{
    for (int i = 0; i < FILES; i++)
        if (files[i].used && !strcmp(files[i].name, path + 1))
            return &files[i];
    return NULL;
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
    if (!strcmp(path, "/violations")) {
        st->st_mode = S_IFREG | 0444;
        st->st_size = 16;
        return 0;
    }
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    if (e) {
        st->st_mode = S_IFREG | 0644;
        st->st_size = (off_t)e->size;
        st->st_ino = (ino_t)(e - files) + 10;
    }
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int list(const char *path, void *buffer, fuse_fill_dir_t fill, off_t offset,
                struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    if (strcmp(path, "/"))
        return -ENOENT;
    fill(buffer, ".", NULL, 0, 0);
    fill(buffer, "..", NULL, 0, 0);
    fill(buffer, "violations", NULL, 0, 0);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < FILES; i++)
        if (files[i].used)
            fill(buffer, files[i].name, NULL, 0, 0);
    pthread_mutex_unlock(&lock);
    return 0;
}
static int create_file(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)mode;
    if (strlen(path + 1) >= sizeof(files[0].name) || strchr(path + 1, '/'))
        return -EINVAL;
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    int result = e ? -EEXIST : -ENOSPC;
    for (int i = 0; !e && i < FILES; i++)
        if (!files[i].used) {
            e = &files[i];
            memset(e, 0, sizeof(*e));
            e->used = 1;
            strcpy(e->name, path + 1);
            e->handles = 1;
            fi->fh = (uint64_t)i;
            result = 0;
            break;
        }
    pthread_mutex_unlock(&lock);
    return result;
}
static int open_file(const char *path, struct fuse_file_info *fi)
{
    if (!strcmp(path, "/violations")) {
        fi->fh = FILES;
        return 0;
    }
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    if (e) {
        e->handles++;
        fi->fh = (uint64_t)(e - files);
    }
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int release_file(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    if (fi->fh == FILES)
        return 0;
    /* The handle stays open for as long as the release takes. */
    if (release_ms) {
        struct timespec pause = {release_ms / 1000, (release_ms % 1000) * 1000000L};
        nanosleep(&pause, NULL);
    }
    pthread_mutex_lock(&lock);
    if (files[fi->fh].handles)
        files[fi->fh].handles--;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int read_file(const char *path, char *out, size_t size, off_t offset,
                     struct fuse_file_info *fi)
{
    (void)path;
    pthread_mutex_lock(&lock);
    char report[32];
    const char *from;
    size_t have;
    if (fi->fh == FILES) {
        have = (size_t)snprintf(report, sizeof(report), "%u\n", violations);
        from = report;
    } else {
        have = files[fi->fh].size;
        from = files[fi->fh].data;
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
    if (fi->fh == FILES)
        return -EACCES;
    if ((size_t)offset + size > BYTES)
        return -EFBIG;
    pthread_mutex_lock(&lock);
    struct entry *e = &files[fi->fh];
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
    struct entry *e = find(path);
    if (e)
        e->size = (size_t)size;
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int remove_file(const char *path)
{
    pthread_mutex_lock(&lock);
    struct entry *e = find(path);
    if (e) {
        violations += e->handles != 0;
        e->used = 0;
    }
    pthread_mutex_unlock(&lock);
    return e ? 0 : -ENOENT;
}
static int rename_file(const char *from, const char *to, unsigned flags)
{
    if (flags || strlen(to + 1) >= sizeof(files[0].name))
        return -EINVAL;
    pthread_mutex_lock(&lock);
    struct entry *source = find(from), *target = find(to);
    if (source && target && target != source) {
        violations += target->handles != 0;
        target->used = 0;
    }
    if (source)
        strcpy(source->name, to + 1);
    pthread_mutex_unlock(&lock);
    return source ? 0 : -ENOENT;
}
int main(int argc, char **argv)
{
    const char *delay = getenv("QFUSE_ORDER_RELEASE_MS");
    release_ms = delay ? atol(delay) : 0;
    struct fuse_operations ops = {.getattr = attributes,
                                  .readdir = list,
                                  .create = create_file,
                                  .open = open_file,
                                  .release = release_file,
                                  .read = read_file,
                                  .write = write_file,
                                  .truncate = truncate_file,
                                  .unlink = remove_file,
                                  .rename = rename_file};
    return fuse_main(argc, argv, &ops, NULL);
}
