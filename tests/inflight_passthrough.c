/* SPDX-License-Identifier: MIT
 * Test-only interception of the locked upstream passthrough callback table.
 * The upstream read runs normally, except one selected request can be held
 * before reply so a separate client is demonstrably REPLY-blocked at death.
 */
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include "inflight_protocol.h"

extern int qf_upstream_passthrough_main(int, char **);
static int (*upstream_read)(const char *, char *, size_t, off_t, struct fuse_file_info *);
static int notify_fd = -1, release_fd = -1, bypass, force_eof;
static const char *held_path;
static const char *release_notice_path;
static int (*upstream_release)(const char *, struct fuse_file_info *);
static int notified_release(const char *path, struct fuse_file_info *fi)
{
    int result = upstream_release ? upstream_release(path, fi) : 0;
    if (release_notice_path && !strcmp(path, release_notice_path)) {
        struct fuse_context *context = fuse_get_context();
        struct qf_inflight_event event = {context ? context->pid : -1, -3};
        if (write(notify_fd, &event, sizeof(event)) != sizeof(event))
            return -EIO;
    }
    return result;
}
static int (*upstream_mkdir)(const char *, mode_t);
static int (*upstream_rename)(const char *, const char *, unsigned int);
static int namespace_hold(const char *path, off_t marker)
{
    if (!held_path || strcmp(path, held_path))
        return 0;
    struct fuse_context *context = fuse_get_context();
    if (!context)
        return -EIO;
    struct qf_inflight_event event = {context->pid, marker};
    if (write(notify_fd, &event, sizeof(event)) != sizeof(event))
        return -EIO;
    if (!bypass) {
        char release;
        if (read(release_fd, &release, 1) != 1)
            return -EIO;
    }
    return 0;
}
static int held_mkdir(const char *path, mode_t mode)
{
    int e = namespace_hold(path, -1);
    return e ? e : upstream_mkdir(path, mode);
}
static int (*upstream_held_open)(const char *, struct fuse_file_info *);
static int held_open(const char *path, struct fuse_file_info *fi)
{
    int e = namespace_hold(path, -6);
    return e ? e : upstream_held_open(path, fi);
}
static int (*upstream_create)(const char *, mode_t, struct fuse_file_info *);
static int held_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    int e = namespace_hold(path, -7);
    return e ? e : upstream_create(path, mode, fi);
}
static int (*upstream_held_getattr)(const char *, struct stat *, struct fuse_file_info *);
static int held_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    int e = namespace_hold(path, -8);
    return e ? e : upstream_held_getattr(path, st, fi);
}
static int held_rename(const char *from, const char *to, unsigned int flags)
{
    int e = namespace_hold(from, -2);
    return e ? e : upstream_rename(from, to, flags);
}

static int (*upstream_flush)(const char *, struct fuse_file_info *);
static int hold_flush, flush_error;
static _Atomic int read_held;
static int checked_flush(const char *path, struct fuse_file_info *fi)
{
    int held = hold_flush && atomic_load(&read_held) && held_path && !strcmp(path, held_path);
    if (held) {
        int e = namespace_hold(path, -4);
        if (e)
            return e;
    }
    int result = flush_error ? -EIO : upstream_flush ? upstream_flush(path, fi) : 0;
    if (held && !result) {
        struct qf_inflight_event event = {fuse_get_context()->pid, -5};
        if (write(notify_fd, &event, sizeof(event)) != sizeof(event))
            return -EIO;
    }
    return result;
}

static int held_read(const char *path, char *out, size_t size, off_t offset,
                     struct fuse_file_info *fi)
{
    if (force_eof)
        return 0;
    if (offset == QF_INFLIGHT_CHUNK && held_path && !strcmp(path, held_path)) {
        atomic_store(&read_held, 1);
        struct fuse_context *context = fuse_get_context();
        if (!context)
            return -EIO;
        struct qf_inflight_event event = {context->pid, offset};
        if (write(notify_fd, &event, sizeof(event)) != sizeof(event))
            return -EIO;
        if (!bypass) {
            char release;
            if (read(release_fd, &release, 1) != 1)
                return -EIO;
        }
    }
    return upstream_read(path, out, size, offset, fi);
}

/* Optional record of every filesystem open, so tests can tell which client
 * operations reach the filesystem's open callback. */
static const char *open_log;
static int (*upstream_open)(const char *, struct fuse_file_info *);
static int (*upstream_opendir)(const char *, struct fuse_file_info *);
static void log_open(const char *kind, const char *path)
{
    int fd = open(open_log, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0)
        return;
    char line[4200];
    int n = snprintf(line, sizeof(line), "%s %s\n", kind, path);
    if (n > 0 && (size_t)n < sizeof(line) && write(fd, line, (size_t)n) != n)
        n = -1;
    close(fd);
}
static int logged_open(const char *path, struct fuse_file_info *fi)
{
    log_open("open", path);
    return upstream_open(path, fi);
}
static int logged_opendir(const char *path, struct fuse_file_info *fi)
{
    log_open("opendir", path);
    return upstream_opendir ? upstream_opendir(path, fi) : 0;
}

struct stat_filler {
    void *buffer;
    fuse_fill_dir_t filler;
    const char *path;
    int error;
};
static int (*upstream_readdir)(const char *, void *, fuse_fill_dir_t, off_t,
                              struct fuse_file_info *, enum fuse_readdir_flags);
static int stat_fill(void *data, const char *name, const struct stat *hint, off_t offset,
                     enum fuse_fill_dir_flags flags)
{
    (void)hint; (void)flags;
    struct stat_filler *f = data;
    char path[4097];
    int n = snprintf(path, sizeof(path), "%s%s%s", f->path, !strcmp(f->path,"/") ? "" : "/", name);
    if (n < 0 || (size_t)n >= sizeof(path)) { f->error = -ENAMETOOLONG; return 1; }
    struct stat st;
    if (lstat(path, &st)) { f->error = -errno; return 1; }
    return f->filler(f->buffer, name, &st, offset, FUSE_FILL_DIR_PLUS);
}
static int stat_readdir(const char *path, void *buffer, fuse_fill_dir_t filler, off_t offset,
                        struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    if (getenv("QFUSE_DIR_STAT_NULL")) {
        (void)filler(buffer,"invalid",NULL,0,FUSE_FILL_DIR_PLUS);
        return 0;
    }
    struct stat_filler f = {buffer, filler, path, 0};
    int e = upstream_readdir(path, &f, stat_fill, offset, fi, flags);
    return e ? e : f.error;
}
int qf_inflight_main(int argc, char **argv, const struct fuse_operations *ops, size_t size,
                     void *data)
{
    if (!ops || size < offsetof(struct fuse_operations, read) + sizeof(ops->read) ||
        size > sizeof(*ops) || !ops->read)
        return 2;
    struct fuse_operations wrapped = {0};
    memcpy(&wrapped, ops, size);
    const char *notify = getenv("QFUSE_INFLIGHT_NOTIFY_FD");
    const char *release = getenv("QFUSE_INFLIGHT_RELEASE_FD");
    held_path = getenv("QFUSE_INFLIGHT_PATH");
    force_eof = getenv("QFUSE_TEST_FORCE_EOF") != NULL;
    upstream_read = wrapped.read;
    open_log = getenv("QFUSE_OPEN_LOG");
    if (open_log && wrapped.open) {
        upstream_open = wrapped.open;
        wrapped.open = logged_open;
        upstream_opendir = wrapped.opendir;
        wrapped.opendir = logged_opendir;
    }
    if (getenv("QFUSE_DIR_STAT_FULL") || getenv("QFUSE_DIR_STAT_NULL")) {
        upstream_readdir = wrapped.readdir;
        wrapped.readdir = stat_readdir;
    }
    if (notify && release && held_path) {
        notify_fd = atoi(notify);
        release_fd = atoi(release);
        bypass = getenv("QFUSE_INFLIGHT_BYPASS_HOLD") != NULL;
        release_notice_path = getenv("QFUSE_RELEASE_NOTICE_PATH");
        if (release_notice_path) {
            upstream_release = wrapped.release;
            wrapped.release = notified_release;
        }
        hold_flush = getenv("QFUSE_HOLD_FLUSH") != NULL;
        flush_error = getenv("QFUSE_FLUSH_ERROR") != NULL;
        if (hold_flush || flush_error || getenv("QFUSE_ENABLE_FLUSH")) {
            upstream_flush = wrapped.flush;
            wrapped.flush = checked_flush;
        }
        const char *operation = getenv("QFUSE_INFLIGHT_OPERATION");
        if (operation && !strcmp(operation, "mkdir") && wrapped.mkdir) {
            upstream_mkdir = wrapped.mkdir;
            wrapped.mkdir = held_mkdir;
        } else if (operation && !strcmp(operation, "rename") && wrapped.rename) {
            upstream_rename = wrapped.rename;
            wrapped.rename = held_rename;
        } else if (operation && !strcmp(operation, "open") && wrapped.open) {
            upstream_held_open = wrapped.open;
            wrapped.open = held_open;
        } else if (operation && !strcmp(operation, "create") && wrapped.create) {
            upstream_create = wrapped.create;
            wrapped.create = held_create;
        } else if (operation && !strcmp(operation, "getattr") && wrapped.getattr) {
            upstream_held_getattr = wrapped.getattr;
            wrapped.getattr = held_getattr;
        } else
            wrapped.read = held_read;
    }
    if (force_eof)
        wrapped.read = held_read;
    return fuse_main_real(argc, argv, &wrapped, size, data);
}

int main(int argc, char **argv)
{
    return qf_upstream_passthrough_main(argc, argv);
}
