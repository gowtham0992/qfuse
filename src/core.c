/* SPDX-License-Identifier: MIT */
#include <qfuse/core.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static _Thread_local struct fuse_context *current_context;

struct fuse_context *fuse_get_context(void)
{
    return current_context;
}

static struct fuse_context context_for(struct qf_identity who, void *data)
{
    struct fuse_context context = {0};
    context.uid = who.uid;
    context.gid = who.gid;
    context.pid = who.pid;
    context.umask = who.umask;
    context.private_data = data;
    return context;
}

int qf_session_start_owned(struct qf_session *s, const struct fuse_operations *ops, size_t size,
                           void *data, struct qf_identity who, struct fuse *owner)
{
    if (!s || !ops || size == 0 || size > sizeof(*ops))
        return -EINVAL;
    /* Caller supplies a fresh or stopped session. */
    memset(s, 0, sizeof(*s));
    memcpy(&s->ops, ops, size);
    s->private_data = data;
    s->max_read = s->max_write = QF_TRANSFER_LIMIT;
    s->readdir_plus = 1;
    s->lifecycle_context = context_for(who, data);
    s->lifecycle_context.fuse = owner;
    if (s->ops.init) {
        /* There is no kernel connection on QNX. Report the protocol revision
         * this libfuse release speaks, the transfer sizes callbacks really
         * receive, and only the one capability the backend provides. */
        struct fuse_conn_info conn = {0};
        conn.proto_major = 7;
        conn.proto_minor = 38;
        conn.max_write = QF_TRANSFER_LIMIT;
        conn.max_read = QF_TRANSFER_LIMIT;
        conn.max_readahead = QF_TRANSFER_LIMIT;
        conn.capable = FUSE_CAP_READDIRPLUS;
        conn.want = FUSE_CAP_READDIRPLUS;
        conn.time_gran = 1;
        struct fuse_context *saved = current_context;
        current_context = &s->lifecycle_context;
        s->private_data = s->ops.init(&conn, &s->config);
        current_context = saved;
        /* A filesystem may lower the transfer sizes and decline capabilities.
         * It cannot raise them, and a callback is never given less than a page. */
        if (conn.max_write >= 4096 && conn.max_write < QF_TRANSFER_LIMIT)
            s->max_write = conn.max_write;
        if (conn.max_read >= 4096 && conn.max_read < QF_TRANSFER_LIMIT)
            s->max_read = conn.max_read;
        s->readdir_plus = (conn.want & FUSE_CAP_READDIRPLUS) != 0;
    }
    s->lifecycle_context.private_data = s->private_data;
    s->ready = 1;
    return 0;
}

int qf_session_start(struct qf_session *s, const struct fuse_operations *ops, size_t size,
                     void *data, struct qf_identity who)
{
    return qf_session_start_owned(s, ops, size, data, who, NULL);
}

static void attr_cache_free(struct qf_session *s);
void qf_session_stop(struct qf_session *s)
{
    if (!s || !s->ready)
        return;
    s->ready = 0;
    if (s->ops.destroy) {
        struct fuse_context *saved = current_context;
        current_context = &s->lifecycle_context;
        s->ops.destroy(s->private_data);
        current_context = saved;
    }
    attr_cache_free(s);
}

int qf_request_init(struct qf_request *r, struct qf_session *s, struct qf_identity who)
{
    if (!r || !s || !s->ready)
        return -EINVAL;
    r->session = s;
    r->context = context_for(who, s->private_data);
    r->context.fuse = s->lifecycle_context.fuse;
    return 0;
}

static int validate(struct qf_request *r, const char *path)
{
    if (!r || !r->session || !r->session->ready)
        return -EINVAL;
    if (!path || path[0] != '/')
        return -EINVAL;
    size_t length = strnlen(path, 4097);
    if (length > 4096)
        return -ENAMETOOLONG;
    /* Adapter must supply canonical, mount-relative absolute paths. */
    for (const char *p = path + 1; *p;) {
        const char *end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
            return -EINVAL;
        if (!end)
            break;
        p = end + 1;
        if (!*p)
            return -EINVAL;
    }
    return 0;
}

/* Preserve context across nested callbacks as well as worker threads. */
#define INVOKE(r, expression, output)                                                              \
    do {                                                                                           \
        struct fuse_context *saved = current_context;                                              \
        current_context = &(r)->context;                                                           \
        unsigned token = 0;                                                                        \
        int enter = (r)->session->callback_pause ? (r)->session->callback_pause(&token) : 0;       \
        (output) = enter ? enter : (expression);                                                   \
        if (!enter && (r)->session->callback_resume)                                               \
            (r)->session->callback_resume(token);                                                  \
        current_context = saved;                                                                   \
    } while (0)
#define CALL(r, expression)                                                                        \
    do {                                                                                           \
        int result;                                                                                \
        INVOKE(r, expression, result);                                                             \
        return result;                                                                             \
    } while (0)

/* Attribute cache. One generation counter covers the whole mount: every
 * operation that can change an attribute advances it before and after its
 * callback, and a kept result is used only while the counter still has the
 * value it had before that result's getattr began. A getattr that overlaps a
 * change is therefore never kept, and no change made through the mount is
 * ever answered from the cache. */
#define ATTR_SLOTS 2048
struct qf_attr_cache {
    pthread_mutex_t mutex;
    uint64_t ttl_ns;
    _Atomic uint64_t generation;
    _Atomic unsigned long hits, misses;
    struct {
        char *path;
        struct stat st;
        uint64_t expires, generation;
    } slot[ATTR_SLOTS];
};
static uint64_t attr_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
static unsigned attr_slot(const char *path)
{
    unsigned hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        hash = (hash ^ *p) * 16777619u;
    return hash % ATTR_SLOTS;
}
int qf_attr_cache_enable(struct qf_session *s, uint64_t ttl_ns)
{
    if (!s || !ttl_ns || s->attr_cache)
        return -EINVAL;
    struct qf_attr_cache *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    if (pthread_mutex_init(&c->mutex, NULL)) {
        free(c);
        return -ENOMEM;
    }
    c->ttl_ns = ttl_ns;
    s->attr_cache = c;
    return 0;
}
void qf_attr_cache_counts(struct qf_session *s, unsigned long *hits, unsigned long *misses)
{
    *hits = s && s->attr_cache ? atomic_load(&s->attr_cache->hits) : 0;
    *misses = s && s->attr_cache ? atomic_load(&s->attr_cache->misses) : 0;
}
static void attr_changed(struct qf_session *s)
{
    if (s->attr_cache)
        atomic_fetch_add(&s->attr_cache->generation, 1);
}
static void attr_cache_free(struct qf_session *s)
{
    struct qf_attr_cache *c = s->attr_cache;
    if (!c)
        return;
    s->attr_cache = NULL;
    for (unsigned i = 0; i < ATTR_SLOTS; i++)
        free(c->slot[i].path);
    pthread_mutex_destroy(&c->mutex);
    free(c);
}
/* A callback that can change what getattr reports. */
#define CALL_CHANGING(r, expression)                                                               \
    do {                                                                                           \
        int result;                                                                                \
        attr_changed((r)->session);                                                                \
        INVOKE(r, expression, result);                                                             \
        attr_changed((r)->session);                                                                \
        return result;                                                                             \
    } while (0)

/*
 * As in libfuse, only open, create and opendir set the handle that later
 * callbacks see. libfuse gives readdir and releasedir a fresh fuse_file_info
 * filled from the handle opendir returned, and the file callbacks the
 * kernel's per-request copy, so anything another callback writes into fi is
 * dropped. SSHFS's directory cache depends on that. Every other callback
 * therefore gets a private copy.
 */
static struct fuse_file_info *fi_copy(struct fuse_file_info *copy, const struct fuse_file_info *fi)
{
    if (!fi)
        return NULL;
    *copy = *fi;
    return copy;
}

int qf_getattr(struct qf_request *r, const char *path, struct stat *st, struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!st)
        return -EINVAL;
    if (!r->session->ops.getattr)
        return -ENOSYS;
    struct qf_attr_cache *c = r->session->attr_cache;
    unsigned index = 0;
    uint64_t generation = 0;
    if (c) {
        index = attr_slot(path);
        generation = atomic_load(&c->generation);
        /* A request that names an open handle is always passed on. */
        if (!fi) {
            pthread_mutex_lock(&c->mutex);
            int hit = c->slot[index].path && c->slot[index].generation == generation &&
                      attr_now() < c->slot[index].expires && !strcmp(c->slot[index].path, path);
            if (hit)
                *st = c->slot[index].st;
            pthread_mutex_unlock(&c->mutex);
            if (hit) {
                atomic_fetch_add(&c->hits, 1);
                return 0;
            }
        }
        atomic_fetch_add(&c->misses, 1);
    }
    memset(st, 0, sizeof(*st));
    int result;
    struct fuse_file_info call;
    INVOKE(r, r->session->ops.getattr(path, st, fi_copy(&call, fi)), result);
    if (c && !result && atomic_load(&c->generation) == generation) {
        char *copy = strdup(path);
        if (copy) {
            pthread_mutex_lock(&c->mutex);
            free(c->slot[index].path);
            c->slot[index].path = copy;
            c->slot[index].st = *st;
            c->slot[index].generation = generation;
            c->slot[index].expires = attr_now() + c->ttl_ns;
            pthread_mutex_unlock(&c->mutex);
        }
    }
    return result;
}

int qf_open(struct qf_request *r, const char *path, struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!fi)
        return -EINVAL;
    /* FUSE permits omitting open when no per-handle state is needed. */
    if (!r->session->ops.open)
        return 0;
    CALL(r, r->session->ops.open(path, fi));
}

int qf_read(struct qf_request *r, const char *path, char *buf, size_t size, off_t offset,
            struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if ((!buf && size) || !fi || offset < 0)
        return -EINVAL;
    if (size > INT_MAX || (size && offset > INT64_MAX - (off_t)size))
        return -EOVERFLOW;
    if (!r->session->ops.read)
        return -ENOSYS;
    if (size == 0)
        return 0;
    int result;
    struct fuse_file_info call;
    INVOKE(r, r->session->ops.read(path, buf, size, offset, fi_copy(&call, fi)), result);
    /* A callback that over-reports must not cause an oversized reply. */
    return result > 0 && (size_t)result > size ? -EIO : result;
}

int qf_readdir(struct qf_request *r, const char *path, void *buf, fuse_fill_dir_t filler,
               off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!filler || !fi || offset < 0)
        return -EINVAL;
    if (!r->session->ops.readdir)
        return -ENOSYS;
    struct fuse_file_info call;
    CALL(r, r->session->ops.readdir(path, buf, filler, offset, fi_copy(&call, fi), flags));
}

int qf_release(struct qf_request *r, const char *path, struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!fi)
        return -EINVAL;
    if (!r->session->ops.release)
        return 0;
    struct fuse_file_info call;
    /* Closing a handle that could not write changes no attribute. */
    if ((fi->flags & O_ACCMODE) == O_RDONLY)
        CALL(r, r->session->ops.release(path, fi_copy(&call, fi)));
    CALL_CHANGING(r, r->session->ops.release(path, fi_copy(&call, fi)));
}

int qf_opendir(struct qf_request *r, const char *path, struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!fi)
        return -EINVAL;
    if (!r->session->ops.opendir)
        return 0;
    CALL(r, r->session->ops.opendir(path, fi));
}

int qf_releasedir(struct qf_request *r, const char *path, struct fuse_file_info *fi)
{
    int error = validate(r, path);
    if (error)
        return error;
    if (!fi)
        return -EINVAL;
    if (!r->session->ops.releasedir)
        return 0;
    struct fuse_file_info call;
    CALL(r, r->session->ops.releasedir(path, fi_copy(&call, fi)));
}

int qf_create(struct qf_request *r, const char *p, mode_t mode, struct fuse_file_info *fi)
{
    int e = validate(r, p);
    if (e)
        return e;
    if (!fi)
        return -EINVAL;
    /* Once the file is open the kernel clears the creation flags, so the
     * callbacks that follow never see them; the stored handle must not
     * either. */
    const int creation = O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC;
    if (r->session->ops.create) {
        int created;
        attr_changed(r->session);
        INVOKE(r, r->session->ops.create(p, mode, fi), created);
        attr_changed(r->session);
        fi->flags &= ~creation;
        return created;
    }
    /* A filesystem without create is given mknod and then open, which is what
     * the Linux kernel falls back to. The open is of a file that now exists. */
    if (!r->session->ops.mknod)
        return -ENOSYS;
    int made;
    attr_changed(r->session);
    INVOKE(r, r->session->ops.mknod(p, S_IFREG | mode, 0), made);
    attr_changed(r->session);
    if (made < 0 || !r->session->ops.open)
        return made;
    fi->flags &= ~creation;
    int opened;
    INVOKE(r, r->session->ops.open(p, fi), opened);
    return opened;
}
int qf_write(struct qf_request *r, const char *p, const char *buf, size_t size, off_t off,
             struct fuse_file_info *fi)
{
    int e = validate(r, p);
    if (e)
        return e;
    if ((!buf && size) || !fi || off < 0)
        return -EINVAL;
    if (size > INT_MAX || (size && off > INT64_MAX - (off_t)size))
        return -EOVERFLOW;
    if (!r->session->ops.write)
        return -ENOSYS;
    if (!size)
        return 0;
    int n;
    attr_changed(r->session);
    struct fuse_file_info call;
    INVOKE(r, r->session->ops.write(p, buf, size, off, fi_copy(&call, fi)), n);
    attr_changed(r->session);
    return n > 0 && (size_t)n > size ? -EIO : n;
}
#define VALIDATE_OP(name)                                                                          \
    int e = validate(r, p);                                                                        \
    if (e)                                                                                         \
        return e;                                                                                  \
    if (!r->session->ops.name)                                                                     \
    return -ENOSYS
int qf_truncate(struct qf_request *r, const char *p, off_t size, struct fuse_file_info *fi)
{
    VALIDATE_OP(truncate);
    if (size < 0)
        return -EINVAL;
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.truncate(p, size, fi_copy(&call, fi)));
}
int qf_mkdir(struct qf_request *r, const char *p, mode_t mode)
{
    VALIDATE_OP(mkdir);
    CALL_CHANGING(r, r->session->ops.mkdir(p, mode));
}
int qf_unlink(struct qf_request *r, const char *p)
{
    VALIDATE_OP(unlink);
    CALL_CHANGING(r, r->session->ops.unlink(p));
}
int qf_rmdir(struct qf_request *r, const char *p)
{
    VALIDATE_OP(rmdir);
    CALL_CHANGING(r, r->session->ops.rmdir(p));
}
int qf_rename(struct qf_request *r, const char *p, const char *to)
{
    VALIDATE_OP(rename);
    e = validate(r, to);
    if (e)
        return e;
    CALL_CHANGING(r, r->session->ops.rename(p, to, 0));
}
int qf_symlink(struct qf_request *r, const char *target, const char *p)
{
    VALIDATE_OP(symlink);
    if (!target)
        return -EINVAL;
    if (strnlen(target, 4097) > 4096)
        return -ENAMETOOLONG;
    CALL_CHANGING(r, r->session->ops.symlink(target, p));
}
int qf_readlink(struct qf_request *r, const char *p, char *buf, size_t size)
{
    VALIDATE_OP(readlink);
    if (!buf || !size)
        return -EINVAL;
    memset(buf, 0, size);
    int result;
    INVOKE(r, r->session->ops.readlink(p, buf, size), result);
    return result >= 0 && !memchr(buf, 0, size) ? -EIO : result;
}
int qf_chmod(struct qf_request *r, const char *p, mode_t mode, struct fuse_file_info *fi)
{
    VALIDATE_OP(chmod);
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.chmod(p, mode, fi_copy(&call, fi)));
}
int qf_chown(struct qf_request *r, const char *p, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    VALIDATE_OP(chown);
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.chown(p, uid, gid, fi_copy(&call, fi)));
}
int qf_utimens(struct qf_request *r, const char *p, const struct timespec ts[2],
               struct fuse_file_info *fi)
{
    VALIDATE_OP(utimens);
    if (!ts)
        return -EINVAL;
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.utimens(p, ts, fi_copy(&call, fi)));
}
int qf_statfs(struct qf_request *r, const char *p, struct statvfs *st)
{
    VALIDATE_OP(statfs);
    if (!st)
        return -EINVAL;
    memset(st, 0, sizeof(*st));
    CALL(r, r->session->ops.statfs(p, st));
}
int qf_fsync(struct qf_request *r, const char *p, int data, struct fuse_file_info *fi)
{
    VALIDATE_OP(fsync);
    if (!fi)
        return -EINVAL;
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.fsync(p, data, fi_copy(&call, fi)));
}
int qf_fsyncdir(struct qf_request *r, const char *p, int data, struct fuse_file_info *fi)
{
    int e = validate(r, p);
    if (e)
        return e;
    if (!r->session->ops.fsyncdir)
        return 0;
    struct fuse_file_info call;
    CALL_CHANGING(r, r->session->ops.fsyncdir(p, data, fi ? fi_copy(&call, fi) : NULL));
}
int qf_flush(struct qf_request *r, const char *p, struct fuse_file_info *fi)
{
    int e = validate(r, p);
    if (e)
        return e;
    if (!fi)
        return -EINVAL;
    /* An open that set noflush asked not to be flushed, as libfuse honours. */
    if (!r->session->ops.flush || fi->noflush)
        return 0;
    struct fuse_file_info call;
    fi_copy(&call, fi);
    call.flush = 1;
    /* Closing a handle that could not write changes no attribute. */
    if ((fi->flags & O_ACCMODE) == O_RDONLY)
        CALL(r, r->session->ops.flush(p, &call));
    CALL_CHANGING(r, r->session->ops.flush(p, &call));
}
