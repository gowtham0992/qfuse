/* SPDX-License-Identifier: MIT
 * Native request validation and writable high-level callback dispatch.
 * Included by qnx_backend.c so the node/OCB implementation stays private.
 */
static int redirect_parent(resmgr_context_t *, io_open_t *, char *, struct qf_request *,
                           struct _client_info *, const char *);

static int redirect_link(resmgr_context_t *, io_open_t *, const char *, struct qf_request *,
                         const char *);

static int connect_path(resmgr_context_t *ctp, const struct _io_connect *msg, char path[4097])
{
    size_t len = msg->path_len;
    if (!len || len > 4096)
        return ENAMETOOLONG;
    path[0] = '/';
    if (resmgr_msgget(ctp, path + 1, len, offsetof(struct _io_connect, path)) != (ssize_t)len)
        return EINVAL;
    if (path[len] || strnlen(path + 1, len) != len - 1)
        return EINVAL;
    return 0;
}
/* The client's path ended in "/" (DIR) or "/." (DOT): it names a directory. */
static int wants_directory(const struct _io_connect *connect)
{
    return connect->eflag & (_IO_CONNECT_EFLAG_DIR | _IO_CONNECT_EFLAG_DOT);
}
/* What the native filesystem returns for creating a non-directory at such a
 * path when nothing is there. */
static int missing_directory(const struct _io_connect *connect)
{
    return connect->eflag & _IO_CONNECT_EFLAG_DOT ? ENOENT : ENOTDIR;
}
/* Write permission on the directory holding PATH. Callers check this after
 * they know whether PATH exists, so that EEXIST and ENOENT come first, as
 * they do natively. */
static int parent_writable(resmgr_context_t *ctp, struct qf_request *r, const char *path,
                           struct _client_info *info)
{
    char parent[4097];
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (slash == parent)
        parent[1] = 0;
    else
        *slash = 0;
    struct stat st;
    int result = qf_getattr(r, parent, &st, NULL);
    if (result < 0)
        return -result;
    iofunc_attr_t a;
    iofunc_attr_init(&a, st.st_mode, NULL, NULL);
    update_attr(&a, &st);
    return iofunc_check_access(ctp, &a, S_IWRITE, info);
}
static int check_parents(resmgr_context_t *ctp, struct qf_request *r, char *path,
                         struct _client_info *info, int modify)
{
    for (char *p = path;; p++) {
        if (*p && *p != '/')
            continue;
        char saved = *p;
        *p = 0;
        if ((p == path && path[1]) || (p != path && saved == '/')) {
            struct stat st;
            int result = qf_getattr(r, p == path ? "/" : path, &st, NULL);
            if (result < 0) {
                *p = saved;
                return -result;
            }
            if (!S_ISDIR(st.st_mode)) {
                *p = saved;
                return ENOTDIR;
            }
            iofunc_attr_t a;
            iofunc_attr_init(&a, st.st_mode, NULL, NULL);
            update_attr(&a, &st);
            int access = S_IEXEC;
            if (modify && !strchr(p + 1, '/'))
                access |= S_IWRITE;
            int error = iofunc_check_access(ctp, &a, access, info);
            *p = saved;
            if (error)
                return error;
        } else
            *p = saved;
        if (!saved)
            break;
    }
    return 0;
}
static int creation_owner(struct qf_request *r, const char *path, struct fuse_file_info *fi,
                          struct _client_info *info)
{
    /* The daemon is privileged; passthrough callbacks otherwise create as root.
       Root callers may intentionally use a remote account with different IDs. */
    if (info->cred.euid == geteuid())
        return 0;
    char parent[4097];
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (slash == parent)
        parent[1] = 0;
    else
        *slash = 0;
    struct stat st, p;
    int result = qf_getattr(r, parent, &p, NULL);
    if (result < 0)
        return -result;
    result = qf_getattr(r, path, &st, fi);
    if (result < 0)
        return -result;
    gid_t gid = (p.st_mode & S_ISGID) ? p.st_gid : info->cred.egid;
    if (st.st_uid == info->cred.euid && st.st_gid == gid)
        return 0;
    result = qf_chown(r, path, info->cred.euid, gid, fi);
    return result < 0 ? -result : 0;
}
static int caller_in_group(const struct _client_info *info, gid_t gid)
{
    if (info->cred.egid == gid)
        return 1;
    for (unsigned i = 0; i < info->cred.ngroups; i++)
        if (info->cred.grouplist[i] == gid)
            return 1;
    return 0;
}
static int writable(void)
{
    return server.owner->readonly ? EROFS : 0;
}
static int refresh(struct qf_request *r, struct open_file *f)
{
    struct node *n = (struct node *)f->base.attr;
    struct stat st;
    int status = qf_getattr(r, n->path, &st, file_info(f));
    if (!status)
        update_attr(&n->attr, &st);
    return status < 0 ? -status : 0;
}
/* A file written or truncated by anyone but root loses its set-ID and sticky
 * bits, as on QNX's own filesystems (open with O_TRUNC does not clear them). The iofunc layer clears them in its own copy of the
 * attributes while it verifies the request, so BEFORE is the mode from before
 * that; the filesystem still has to be told. */
static void drop_special_bits(struct qf_request *r, struct open_file *f,
                              const struct _client_info *info, mode_t before)
{
    struct node *n = f->node;
    if (info->cred.euid == 0 || !S_ISREG(before) || !(before & 07000))
        return;
    if (!qf_chmod(r, n->path, before & 0777, file_info(f)))
        n->attr.mode &= ~(mode_t)07000;
    else
        n->attr.mode = before;
}
static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *base)
{
    int e = writable();
    if (e)
        return e;
    mode_t before = base->attr->mode;
    e = iofunc_write_verify(ctp, msg, base, NULL);
    if (e)
        return e;
    if (!S_ISREG(base->attr->mode))
        return S_ISDIR(base->attr->mode) ? EISDIR : EINVAL;
    unsigned xtype = msg->i.xtype & _IO_XTYPE_MASK;
    off_t off = base->offset;
    size_t header = sizeof(msg->i);
    if (xtype == _IO_XTYPE_OFFSET) {
        struct _xtype_offset x;
        if (resmgr_msgget(ctp, &x, sizeof(x), header) != sizeof(x))
            return EINVAL;
        off = x.offset;
        header += sizeof(x);
    } else if (xtype != _IO_XTYPE_NONE)
        return ENOSYS;
    if (off < 0)
        return EINVAL;
    size_t count = _IO_WRITE_GET_NBYTES(msg);
    if (count > TRANSFER_MAX)
        count = TRANSFER_MAX;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    struct open_file *f = (struct open_file *)base;
    struct node *n = (struct node *)base->attr;
    if (!f->handle->opened) {
        e = EBADF;
        goto done;
    }
    if ((base->ioflag & O_APPEND) && xtype == _IO_XTYPE_NONE) {
        e = refresh(&r, f);
        if (e)
            goto done;
        off = base->attr->nbytes;
    }
    if (off > INT64_MAX - (off_t)count) {
        e = EOVERFLOW;
        goto done;
    }
    size_t room = count < READ_LIMIT ? count : READ_LIMIT;
    char *data = malloc(room ? room : 1);
    if (!data) {
        e = ENOMEM;
        goto done;
    }
    /* A callback is given at most READ_LIMIT. A larger write is completed
     * here, piece by piece from the client's message, so the client sees one
     * full write, as on a native filesystem. An error or a short piece after
     * some data is reported as the data written. */
    size_t written = 0;
    int result;
    for (;;) {
        size_t limit = server.session.max_write;
        size_t piece = count - written < limit ? count - written : limit;
        if (resmgr_msgget(ctp, data, piece, header + written) != (ssize_t)piece) {
            result = -EINVAL;
            break;
        }
        result = qf_write(&r, n->path, data, piece, off + (off_t)written, &f->handle->fi);
        if (result <= 0)
            break;
        written += (size_t)result;
        if ((size_t)result < piece || written == count || request_cancelled())
            break;
    }
    free(data);
    if (result < 0 && !written) {
        e = -result;
        goto done;
    }
    /* A write of nothing leaves the position alone, with O_APPEND too. */
    if (xtype == _IO_XTYPE_NONE && written)
        base->offset = off + (off_t)written;
    /* A write of nothing changes nothing, wherever its offset is. */
    if (written && off + (off_t)written > base->attr->nbytes)
        base->attr->nbytes = off + (off_t)written;
    if (written)
        drop_special_bits(&r, f, info, before);
    else
        base->attr->mode = before;
    _IO_SET_WRITE_NBYTES(ctp, written);
    e = EOK;
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_chmod(resmgr_context_t *ctp, io_chmod_t *msg, iofunc_ocb_t *base)
{
    int e = writable();
    if (e)
        return e;
    iofunc_attr_t copy = *base->attr;
    e = iofunc_chmod(ctp, msg, base, &copy);
    if (e)
        return e;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    struct open_file *f = (struct open_file *)base;
    struct node *n = (struct node *)base->attr;
    int result =
        /* The mode iofunc_chmod() granted this client, not the one it asked
         * for: an owner outside the file's group does not get S_ISGID. */
        qf_chmod(&r, n->path, copy.mode & 07777, file_info(f));
    if (result < 0)
        e = -result;
    else
        e = refresh(&r, f);
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_chown(resmgr_context_t *ctp, io_chown_t *msg, iofunc_ocb_t *base)
{
    int e = writable();
    if (e)
        return e;
    iofunc_attr_t copy = *base->attr;
    e = iofunc_chown(ctp, msg, base, &copy);
    if (e)
        return e;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    /* Only root gives a file away, and its owner may move it only to a group
     * the owner is in. QNX's own filesystems refuse with EACCES. */
    if (info->cred.euid != 0) {
        int member = (gid_t)msg->i.gid == info->cred.egid || (gid_t)msg->i.gid == (gid_t)-1;
        for (unsigned i = 0; i < info->cred.ngroups; i++)
            member |= info->cred.grouplist[i] == (gid_t)msg->i.gid;
        int same_owner = (uid_t)msg->i.uid == base->attr->uid || (uid_t)msg->i.uid == (uid_t)-1;
        if (info->cred.euid != base->attr->uid || !same_owner || !member) {
            iofunc_client_info_ext_free(&info);
            return EACCES;
        }
    }
    struct open_file *f = (struct open_file *)base;
    int result = qf_chown(&r, ((struct node *)base->attr)->path, msg->i.uid, msg->i.gid,
                          file_info(f));
    if (result < 0)
        e = -result;
    else
        e = refresh(&r, f);
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_utime(resmgr_context_t *ctp, io_utime_t *msg, iofunc_ocb_t *base)
{
    int e = writable();
    if (e)
        return e;
    iofunc_attr_t copy = *base->attr;
    e = iofunc_utime(ctp, msg, base, &copy);
    if (e)
        return e;
    struct timespec times[2];
    if (msg->i.type == _IO_UTIME64) {
        times[0] = (struct timespec){msg->i64.atime_s, msg->i64.atime_ns};
        times[1] = (struct timespec){msg->i64.mtime_s, msg->i64.mtime_ns};
    } else if (msg->i.cur_flag) {
        times[0].tv_sec = times[1].tv_sec = 0;
        times[0].tv_nsec = times[1].tv_nsec = UTIME_NOW;
    } else {
        times[0] = (struct timespec){msg->i.times._actime, 0};
        times[1] = (struct timespec){msg->i.times._modtime, 0};
    }
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    struct open_file *f = (struct open_file *)base;
    int result = qf_utimens(&r, ((struct node *)base->attr)->path, times,
                            file_info(f));
    if (result < 0)
        e = -result;
    else
        e = refresh(&r, f);
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_space(resmgr_context_t *ctp, io_space_t *msg, iofunc_ocb_t *base)
{
    int e = writable();
    if (e)
        return e;
    mode_t before = base->attr->mode;
    e = iofunc_space_verify(ctp, msg, base, NULL);
    if (e)
        return e;
    if (!S_ISREG(base->attr->mode))
        return S_ISDIR(base->attr->mode) ? EISDIR : EINVAL;
    if (msg->i.subtype != F_FREESP || msg->i.len)
        return ENOTSUP;
    if (msg->i.start > INT64_MAX)
        return EINVAL;
    off_t size = msg->i.start, origin = 0;
    if (msg->i.whence == SEEK_CUR)
        origin = base->offset;
    else if (msg->i.whence == SEEK_END)
        origin = base->attr->nbytes;
    else if (msg->i.whence != SEEK_SET)
        return EINVAL;
    if (origin < 0 || origin > INT64_MAX - size)
        return EOVERFLOW;
    size += origin;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    struct open_file *f = (struct open_file *)base;
    int result = f->handle->opened
                     ? qf_truncate(&r, ((struct node *)base->attr)->path, size, &f->handle->fi)
                     : -EBADF;
    if (result < 0)
        e = -result;
    else {
        base->attr->nbytes = size;
        drop_special_bits(&r, f, info, before);
        msg->o = size;
        e = _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_sync(resmgr_context_t *ctp, io_sync_t *msg, iofunc_ocb_t *base)
{
    int e = iofunc_sync_verify(ctp, msg, base);
    if (e)
        return e;
    if (!S_ISREG(base->attr->mode) && !S_ISDIR(base->attr->mode))
        return EINVAL;
    /* fdatasync() asks for O_DSYNC and fsync() for O_SYNC; libfuse passes
     * the first as datasync. */
    int data = (msg->i.flag & O_DSYNC) && !(msg->i.flag & O_SYNC);
    struct open_file *f = (struct open_file *)base;
    /* A directory without a filesystem handle has nothing to sync, as natively. */
    if (S_ISDIR(base->attr->mode) && !f->handle->opened)
        return EOK;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    const char *path = ((struct node *)base->attr)->path;
    int result;
    if (S_ISDIR(base->attr->mode))
        result = qf_fsyncdir(&r, path, data, &f->handle->fi);
    else {
        struct fuse_file_info *fi = file_info(f);
        result = fi ? qf_fsync(&r, path, data, fi) : -EBADF;
    }
    iofunc_client_info_ext_free(&info);
    return result < 0 ? -result : 0;
}
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *base)
{
    if (trace_messages)
        fprintf(stderr, "QFuse devctl cmd=%x own=%x size=%u\n", msg->i.dcmd,
                (unsigned)QFUSE_CONTROL_GET_INFO, msg->i.nbytes);
    if (msg->i.dcmd == QFUSE_CONTROL_GET_INFO) {
        struct qfuse_mount_info info = {.magic = QFUSE_CONTROL_MAGIC, .version = 1};
        strcpy(info.mountpoint, server.owner->mountpoint);
        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(info);
        iov_t iov[2];
        SETIOV(&iov[0], &msg->o, sizeof(msg->o));
        SETIOV(&iov[1], &info, sizeof(info));
        resmgr_msgreplyv(ctp, iov, 2);
        return _RESMGR_NOREPLY;
    }
    if (msg->i.dcmd != DCMD_FSYS_STATVFS)
        return iofunc_devctl_default(ctp, msg, base);
    if (!namespace_depth &&
        (!claim_payload() || namespace_node((struct node *)base->attr, 0, 0)))
        return EAGAIN;
    struct qf_request r;
    struct _client_info *info = NULL;
    int e = request(ctp, base->ioflag, &r, &info);
    if (e)
        return e;
    struct statvfs st;
    int result = qf_statfs(&r, ((struct node *)base->attr)->path, &st);
    iofunc_client_info_ext_free(&info);
    if (result < 0)
        return -result;
    /* Intrinsic identity belongs to this virtual mount, not its backing FS.
       FUSE's statfs contract ignores the callback's fsid and mount flags. */
    st.f_fsid = server.mount.dev;
    snprintf(st.f_basetype, sizeof(st.f_basetype), "qfuse");
    struct __msg_statvfs out;
    __msg_statvfs_init(&out, &st);
    out.f_flag |= server.mount.flags & (ST_RDONLY | ST_NOSUID);
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = sizeof(out);
    iov_t iov[2];
    SETIOV(&iov[0], &msg->o, sizeof(msg->o));
    SETIOV(&iov[1], &out, sizeof(out));
    resmgr_msgreplyv(ctp, iov, 2);
    return _RESMGR_NOREPLY;
}
static int io_mknod(resmgr_context_t *ctp, io_mknod_t *msg, iofunc_attr_t *handle, void *extra)
{
    (void)handle;
    (void)extra;
    int e = writable();
    if (e)
        return e;
    char path[4097];
    e = connect_path(ctp, &msg->connect, path);
    if (e)
        return e;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, msg->connect.ioflag, &r, &info);
    if (e)
        return e;
    e = redirect_parent(ctp, (io_open_t *)msg, path, &r, info, NULL);
    if (e)
        goto done;
    struct stat st;
    int result = qf_getattr(&r, path, &st, NULL);
    if (!result && S_ISLNK(st.st_mode) && wants_directory(&msg->connect)) {
        /* mkdir("link/") makes the directory the link names, as natively. */
        e = redirect_link(ctp, (io_open_t *)msg, path, &r, NULL);
        goto done;
    }
    if (!result) {
        e = EEXIST;
        goto done;
    }
    if (result != -ENOENT) {
        e = -result;
        goto done;
    }
    if (!S_ISDIR(msg->connect.mode)) {
        e = ENOTSUP;
        goto done;
    }
    e = parent_writable(ctp, &r, path, info);
    if (e)
        goto done;
    result = qf_mkdir(&r, path, msg->connect.mode & 07777);
    e = result < 0 ? -result : 0;
    if (!e) {
        e = creation_owner(&r, path, NULL, info);
        if (e)
            qf_rmdir(&r, path);
    }
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int sticky_check(resmgr_context_t *ctp, struct qf_request *r, char *path,
                        struct _client_info *info)
{
    char parent[4097];
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (slash == parent)
        parent[1] = 0;
    else
        *slash = 0;
    struct stat p, st;
    int result = qf_getattr(r, parent, &p, NULL);
    if (result < 0)
        return -result;
    result = qf_getattr(r, path, &st, NULL);
    if (result < 0)
        return -result;
    if (!(p.st_mode & S_ISVTX) || info->cred.euid == 0 || info->cred.euid == p.st_uid ||
        info->cred.euid == st.st_uid)
        return 0;
    /* QNX's rule has a third way in: the caller may write to the file itself. */
    iofunc_attr_t a;
    iofunc_attr_init(&a, st.st_mode, NULL, NULL);
    update_attr(&a, &st);
    return iofunc_check_access(ctp, &a, S_IWRITE, info) == EOK ? 0 : EPERM;
}
static void rehash_nodes(void)
{
    memset(server.buckets, 0, sizeof(server.buckets));
    for (struct node *n = server.nodes; n; n = n->next) {
        unsigned h = 2166136261u;
        for (const unsigned char *p = (const unsigned char *)n->path; *p; p++)
            h = (h ^ *p) * 16777619u;
        h %= NODE_BUCKETS;
        n->hash_next = server.buckets[h];
        server.buckets[h] = n;
    }
}
static int owned_hidden(const char *path)
{
    if (!server.hidden_count)
        return 0;
    for (struct node *n = server.nodes; n; n = n->next)
        if (n->hidden && !strcmp(n->path, path))
            return 1;
    return 0;
}
struct hidden_change {
    struct node *node;
    char *old_path;
};
static int hide_open(struct qf_request *r, const char *path, struct hidden_change *change)
{
    memset(change, 0, sizeof(*change));
    struct node *node = NULL;
    for (struct node *n = server.nodes; n; n = n->next)
        if (!n->retired && !n->hidden && (n->opens || n->handles) && !strcmp(n->path, path)) {
            node = n;
            break;
        }
    if (!node || !S_ISREG(node->attr.mode))
        return 0;
    char *newpath = malloc(4097);
    if (!newpath)
        return ENOMEM;
    size_t parent = (size_t)(strrchr(path, '/') - path) + 1;
    int status = -EEXIST;
    for (unsigned attempt = 0; attempt < 1000; attempt++) {
        memcpy(newpath, path, parent);
        int n = snprintf(newpath + parent, 4097 - parent, ".qfuse-hidden.%016llx.%u",
                         server.hidden_token, ++server.hidden_sequence);
        if (n < 0 || (size_t)n >= 4097 - parent) {
            free(newpath);
            return ENAMETOOLONG;
        }
        unsigned previous_scopes = namespace_lease.count;
        qf_gate_unextend(&namespace_gate, &namespace_lease);
        if (previous_scopes != namespace_lease.count)
            namespace_changed();
        int reservation = qf_gate_extend(&namespace_gate, &namespace_lease, newpath);
        if (reservation == EBUSY)
            continue;
        if (reservation) {
            free(newpath);
            return reservation;
        }
        struct stat st;
        status = qf_getattr(r, newpath, &st, NULL);
        if (status == -ENOENT)
            break;
        if (status < 0) {
            free(newpath);
            return -status;
        }
    }
    if (status != -ENOENT) {
        free(newpath);
        return EEXIST;
    }
    status = qf_rename(r, path, newpath);
    if (status < 0) {
        free(newpath);
        return -status;
    }
    change->node = node;
    change->old_path = node->path;
    node->path = newpath;
    node->hidden = 1;
    node->attr.nlink = 0;
    server.hidden_count++;
    rehash_nodes();
    return 0;
}
static int undo_hidden(struct qf_request *r, struct hidden_change *change)
{
    if (!change->node)
        return 0;
    int result = qf_rename(r, change->node->path, change->old_path);
    if (result < 0) {
        free(change->old_path);
        change->old_path = NULL;
        return EIO;
    }
    free(change->node->path);
    change->node->path = change->old_path;
    change->old_path = NULL;
    change->node->hidden = 0;
    server.hidden_count--;
    rehash_nodes();
    return 0;
}
static void retire_path(const char *path)
{
    for (struct node *n = server.nodes; n; n = n->next)
        if (!strcmp(n->path, path))
            n->retired = 1;
}
static int io_unlink(resmgr_context_t *ctp, io_unlink_t *msg, iofunc_attr_t *handle, void *extra)
{
    (void)handle;
    (void)extra;
    int e = writable();
    if (e)
        return e;
    char path[4097];
    e = connect_path(ctp, &msg->connect, path);
    if (e)
        return e;
    if (!strcmp(path, "/"))
        return EBUSY;
    if (owned_hidden(path))
        return ENOENT;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, msg->connect.ioflag, &r, &info);
    if (e)
        return e;
    e = redirect_parent(ctp, (io_open_t *)msg, path, &r, info, NULL);
    if (e)
        goto done;
    struct stat st;
    int result = qf_getattr(&r, path, &st, NULL);
    if (result < 0) {
        e = -result;
        goto done;
    }
    int directory = !!(msg->connect.mode & S_IFDIR);
    if (wants_directory(&msg->connect) && S_ISLNK(st.st_mode)) {
        e = redirect_link(ctp, (io_open_t *)msg, path, &r, NULL);
        goto done;
    }
    if ((directory || wants_directory(&msg->connect)) && !S_ISDIR(st.st_mode)) {
        e = ENOTDIR;
        goto done;
    }
    if (!directory && S_ISDIR(st.st_mode)) {
        e = EPERM; /* what unlink() of a directory returns on QNX's own filesystems */
        goto done;
    }
    if (directory && (msg->connect.eflag & _IO_CONNECT_EFLAG_DOT)) {
        e = EINVAL; /* rmdir("dir/.") */
        goto done;
    }
    /* Natively the sticky rule is reported before write permission. */
    e = sticky_check(ctp, &r, path, info);
    if (!e)
        e = parent_writable(ctp, &r, path, info);
    if (e)
        goto done;
    struct hidden_change hidden = {0};
    if (!directory) {
        e = hide_open(&r, path, &hidden);
        if (e)
            goto done;
    }
    if (hidden.node) {
        free(hidden.old_path);
        retire_path(path);
        e = 0;
        goto done;
    }
    result = directory ? qf_rmdir(&r, path) : qf_unlink(&r, path);
    e = result < 0 ? -result : 0;
    if (!e)
        retire_path(path);
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int extra_path(resmgr_context_t *ctp, const struct _io_connect *msg, char out[4097],
                      int canonical)
{
    size_t len = msg->extra_len;
    if (!len || len > 4097)
        return EINVAL;
    char raw[4097];
    /* Connect extras start at the aligned end of the pathname. */
    size_t offset = offsetof(struct _io_connect, path) + msg->path_len;
    offset = (offset + _QNX_MSG_ALIGN - 1) & ~(size_t)(_QNX_MSG_ALIGN - 1);
    if (resmgr_msgget(ctp, raw, len, offset) != (ssize_t)len)
        return EINVAL;
    if (raw[len - 1] || strnlen(raw, len) != len - 1)
        return EINVAL;
    if (canonical && raw[0] != '/') {
        if (len > 4096)
            return ENAMETOOLONG;
        out[0] = '/';
        memcpy(out + 1, raw, len);
    } else
        memcpy(out, raw, len);
    return 0;
}
static int io_link(resmgr_context_t *ctp, io_link_t *msg, iofunc_attr_t *handle,
                   io_link_extra_t *extra)
{
    (void)handle;
    (void)extra;
    int e = writable();
    if (e)
        return e;
    if (msg->connect.extra_type != _IO_CONNECT_EXTRA_SYMLINK)
        return ENOTSUP;
    char path[4097], target[4097];
    e = connect_path(ctp, &msg->connect, path);
    if (e)
        return e;
    e = extra_path(ctp, &msg->connect, target, 0);
    if (e)
        return e;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, msg->connect.ioflag, &r, &info);
    if (e)
        return e;
    e = redirect_parent(ctp, (io_open_t *)msg, path, &r, info, NULL);
    if (e)
        goto done;
    struct stat st;
    int result = qf_getattr(&r, path, &st, NULL);
    if (!result && wants_directory(&msg->connect) && S_ISLNK(st.st_mode)) {
        e = redirect_link(ctp, (io_open_t *)msg, path, &r, NULL);
        goto done;
    }
    if (!result)
        e = wants_directory(&msg->connect) && !S_ISDIR(st.st_mode) ? ENOTDIR : EEXIST;
    else if (result != -ENOENT)
        e = -result;
    else if (wants_directory(&msg->connect))
        e = missing_directory(&msg->connect);
    else
        e = parent_writable(ctp, &r, path, info);
    if (!e) {
        result = qf_symlink(&r, target, path);
        e = result < 0 ? -result : 0;
        /* The link belongs to the caller, as a new file or directory does. */
        if (!e && (e = creation_owner(&r, path, NULL, info)))
            qf_unlink(&r, path);
    }
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_rename(resmgr_context_t *ctp, io_rename_t *msg, iofunc_attr_t *handle,
                     io_rename_extra_t *extra)
{
    (void)handle;
    (void)extra;
    int e = writable();
    if (e)
        return e;
    char to[4097], from[4097];
    e = connect_path(ctp, &msg->connect, to);
    if (e)
        return e;
    e = extra_path(ctp, &msg->connect, from, 1);
    if (e)
        return e;
    if (trace_messages)
        fprintf(stderr, "QFuse rename from=%s to=%s eflag=%x\n", from, to, msg->connect.eflag);
    if (!strcmp(from, "/") || !strcmp(to, "/"))
        return EBUSY;
    if (owned_hidden(from) || owned_hidden(to))
        return ENOENT;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, msg->connect.ioflag, &r, &info);
    if (e)
        return e;
    /* The client resolved the source's directories when it looked the source
     * up. A symlink among the destination's is handed back to it below. */
    e = check_parents(ctp, &r, from, info, 0);
    struct stat moving, exists;
    int status = -ENOENT;
    if (!e) {
        int result = qf_getattr(&r, from, &moving, NULL);
        e = result < 0 ? -result : 0;
    }
    if (!e && !strcmp(from, to)) { /* onto itself: nothing to do and nothing to check */
        /* except with a trailing "/" or "/.": a link is followed, a file refused */
        if (wants_directory(&msg->connect) && S_ISLNK(moving.st_mode))
            e = redirect_link(ctp, (io_open_t *)msg, to, &r, NULL);
        else if (wants_directory(&msg->connect) && !S_ISDIR(moving.st_mode))
            e = ENOTDIR;
        goto done;
    }
    if (!e)
        e = redirect_parent(ctp, (io_open_t *)msg, to, &r, info,
                            S_ISDIR(moving.st_mode) ? from : NULL);
    if (!e) {
        status = qf_getattr(&r, to, &exists, NULL);
        int slash = wants_directory(&msg->connect);
        if (status && status != -ENOENT)
            e = -status;
        else if (!status && slash && S_ISLNK(exists.st_mode))
            e = redirect_link(ctp, (io_open_t *)msg, to, &r, NULL);
        /* Decided here, before an open destination is hidden: afterwards the
         * filesystem would no longer see what is being replaced. */
        else if (!status && S_ISDIR(moving.st_mode) && !S_ISDIR(exists.st_mode))
            e = ENOTDIR;
        else if (!status && !S_ISDIR(moving.st_mode) && S_ISDIR(exists.st_mode))
            e = EISDIR;
        else if (!status && slash && !S_ISDIR(exists.st_mode))
            e = ENOTDIR;
        /* What QNX's own filesystems answer for "new/" and "new/.". */
        else if (status && slash && !S_ISDIR(moving.st_mode))
            e = missing_directory(&msg->connect);
        /* The flag is set when either path ended in "/.". */
        else if (!status && S_ISDIR(moving.st_mode) &&
                 (msg->connect.eflag & _IO_CONNECT_EFLAG_DOT) && strcmp(from, to))
            e = EINVAL;
    }
    if (!e)
        e = sticky_check(ctp, &r, from, info);
    if (!e && status == 0)
        e = sticky_check(ctp, &r, to, info);
    if (!e)
        e = parent_writable(ctp, &r, from, info);
    if (!e)
        e = parent_writable(ctp, &r, to, info);
    if (e)
        goto done;
    /* Allocate all namespace changes before mutating backing storage. */
    size_t len = strlen(from);
    size_t count = 0;
    for (struct node *n = server.nodes; n; n = n->next)
        if (!n->retired && !strncmp(n->path, from, len) && (!n->path[len] || n->path[len] == '/'))
            count++;
    struct node **nodes = calloc(count ? count : 1, sizeof(*nodes));
    char **paths = calloc(count ? count : 1, sizeof(*paths));
    if (!nodes || !paths) {
        free(nodes);
        free(paths);
        e = ENOMEM;
        goto done;
    }
    size_t i = 0;
    for (struct node *n = server.nodes; n; n = n->next)
        if (!n->retired && !strncmp(n->path, from, len) && (!n->path[len] || n->path[len] == '/')) {
            nodes[i] = n;
            size_t size = strlen(to) + strlen(n->path + len) + 1;
            if (size > 4097) {
                e = ENAMETOOLONG;
                break;
            }
            paths[i] = malloc(size);
            if (!paths[i]) {
                e = ENOMEM;
                break;
            }
            snprintf(paths[i], size, "%s%s", to, n->path + len);
            /* The rename callback runs without the state lock. */
            n->pins++;
            i++;
        }
    size_t held = i;
    struct hidden_change hidden = {0};
    if (!e)
        e = hide_open(&r, to, &hidden);
    if (!e) {
        int result = qf_rename(&r, from, to);
        if (result < 0)
            e = -result;
    }
    if (e && hidden.node) {
        int rollback = undo_hidden(&r, &hidden);
        if (rollback)
            e = rollback;
    }
    if (!e)
        free(hidden.old_path);
    if (!e) {
        retire_path(to);
        for (i = 0; i < count; i++) {
            free(nodes[i]->path);
            nodes[i]->path = paths[i];
            paths[i] = NULL;
        }
    }
    /* Rehash existing stable nodes: open handles keep their node identity. */
    if (!e)
        rehash_nodes();
    for (i = 0; i < held; i++)
        nodes[i]->pins--;
    for (i = 0; i < count; i++)
        free(paths[i]);
    free(paths);
    free(nodes);
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int io_readlink(resmgr_context_t *ctp, io_readlink_t *msg, iofunc_attr_t *handle,
                       void *extra)
{
    (void)handle;
    (void)extra;
    if (trace_messages)
        fprintf(stderr, "QFuse readlink handler subtype=%u reply_max=%u\n", msg->connect.subtype,
                msg->connect.reply_max);
    char path[4097], target[4097];
    int e = connect_path(ctp, &msg->connect, path);
    if (e)
        return e;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, msg->connect.ioflag, &r, &info);
    if (e)
        return e;
    e = redirect_parent(ctp, (io_open_t *)msg, path, &r, info, NULL);
    if (e)
        goto done;
    struct stat st;
    if (!e) {
        int result = qf_getattr(&r, path, &st, NULL);
        if (result < 0)
            e = -result;
        else if (wants_directory(&msg->connect) && S_ISLNK(st.st_mode)) {
            /* readlink("link/") asks about what the link names. */
            e = redirect_link(ctp, (io_open_t *)msg, path, &r, NULL);
            goto done;
        } else if (wants_directory(&msg->connect) && !S_ISDIR(st.st_mode))
            e = ENOTDIR;
        else if (!S_ISLNK(st.st_mode))
            e = EINVAL;
    }
    if (!e) {
        int result = qf_readlink(&r, path, target, sizeof(target));
        if (result < 0)
            e = -result;
        else {
            size_t len = strlen(target);
            /* QNX 8 libc consumes a connect-link reply header before the text. */
            struct _io_connect_link_reply reply = {0};
            reply.path_len = len;
            iov_t iov[2];
            SETIOV(&iov[0], &reply, sizeof(reply));
            SETIOV(&iov[1], target, len);
            _RESMGR_STATUS(ctp, len);
            resmgr_msgreplyv(ctp, iov, 2);
            e = _RESMGR_NOREPLY;
        }
    }
done:
    iofunc_client_info_ext_free(&info);
    return e;
}
static int redirect_link(resmgr_context_t *ctp, io_open_t *msg, const char *path,
                         struct qf_request *r, const char *suffix)
{
    if (!suffix && (msg->connect.ioflag & O_NOFOLLOW) && !wants_directory(&msg->connect))
        return ELOOP;
    char target[4097], resolved[8194];
    int result = qf_readlink(r, path, target, sizeof(target));
    if (result < 0)
        return -result;
    if (target[0] == '/')
        result = snprintf(resolved, sizeof(resolved), "%s", target);
    else {
        char parent[4097];
        strcpy(parent, path);
        char *slash = strrchr(parent, '/');
        if (slash == parent)
            parent[1] = 0;
        else
            *slash = 0;
        result = snprintf(resolved, sizeof(resolved), "%s%s%s/%s", server.owner->mountpoint,
                          !strcmp(parent, "/") ? "" : parent, "", target);
    }
    if (result < 0 || result > 4096)
        return ENAMETOOLONG;
    if (suffix) {
        size_t used = strlen(resolved);
        int added = snprintf(resolved + used, sizeof(resolved) - used, "/%s", suffix);
        if (added < 0 || used + (size_t)added > 4096)
            return ENAMETOOLONG;
        result = used + added;
    }
    unsigned eflag = msg->connect.eflag;
    struct _io_connect_link_reply reply = {0};
    reply.eflag = eflag;
    reply.path_len = result + 1;
    _IO_SET_CONNECT_RET(ctp, _IO_CONNECT_RET_LINK);
    iov_t iov[2];
    SETIOV(&iov[0], &reply, sizeof(reply));
    SETIOV(&iov[1], resolved, result + 1);
    resmgr_msgreplyv(ctp, iov, 2);
    return _RESMGR_NOREPLY;
}
static int io_mount(resmgr_context_t *ctp, io_mount_t *msg, iofunc_attr_t *handle,
                    io_mount_extra_t *extra)
{
    (void)handle;
    if (!extra || !(extra->flags & _MOUNT_UNMOUNT))
        return ENOSYS;
    char path[4097];
    int e = connect_path(ctp, &msg->connect, path);
    if (e)
        return e;
    if (strcmp(path, "/"))
        return EINVAL;
    struct qf_request r;
    struct _client_info *info = NULL;
    e = request(ctp, 0, &r, &info);
    if (e)
        return e;
    if (info->cred.euid != 0)
        e = EPERM;
    iofunc_client_info_ext_free(&info);
    if (e)
        return e;
    int refusal = extra->flags & _MOUNT_FORCE ? 0 : unmount_refusal();
    if (refusal) {
        if (trace_messages || getenv("QFUSE_TRACE_BUSY"))
            for (struct node *n = server.nodes; n; n = n->next)
                if (n->opens)
                    fprintf(stderr, "QFuse busy node=%s opens=%u memory-manager=%u\n", n->path,
                            n->opens, n->pager_opens);
        return refusal;
    }
    /* Reply before requesting loop shutdown, so teardown cannot race the reply. */
    resmgr_msgreply(ctp, NULL, 0);
    fuse_exit(server.owner);
    return _RESMGR_NOREPLY;
}

/* Walks the directories of PATH: each must exist, be a directory and be
 * searchable by the client; a symlink is handed back to the client to follow.
 * SOURCE, for rename, is the directory being moved: reaching it means the
 * destination lies inside it. */
static int redirect_parent(resmgr_context_t *ctp, io_open_t *msg, char *path, struct qf_request *r,
                           struct _client_info *info, const char *source)
{
    struct stat st;
    int result = qf_getattr(r, "/", &st, NULL);
    if (result < 0)
        return -result;
    if (!S_ISDIR(st.st_mode))
        return ENOTDIR;
    iofunc_attr_t attr;
    iofunc_attr_init(&attr, st.st_mode, NULL, NULL);
    update_attr(&attr, &st);
    int e = iofunc_check_access(ctp, &attr, S_IEXEC, info);
    if (e)
        return e;
    for (char *p = path + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            result = qf_getattr(r, path, &st, NULL);
            if (result < 0) {
                *p = '/';
                return -result;
            }
            if (S_ISLNK(st.st_mode)) {
                e = redirect_link(ctp, msg, path, r, p + 1);
                *p = '/';
                return e;
            }
            if (!S_ISDIR(st.st_mode)) {
                *p = '/';
                return ENOTDIR;
            }
            iofunc_attr_init(&attr, st.st_mode, NULL, NULL);
            update_attr(&attr, &st);
            e = iofunc_check_access(ctp, &attr, S_IEXEC, info);
            if (!e && source && !strcmp(path, source))
                e = EINVAL;
            *p = '/';
            if (e)
                return e;
        }
    return 0;
}
static int io_close_dup(resmgr_context_t *ctp, io_close_t *msg, iofunc_ocb_t *base)
{
    int result = 0;
    if (S_ISREG(base->attr->mode) && server.session.ops.flush &&
        ((struct open_file *)base)->handle->opened) {
        struct open_file *f = (struct open_file *)base;
        int take_gate = !namespace_depth;
        request_handle(f->handle);
        int flush_ready = 0, locked_operation = 0;
        if (current_request) {
            close_wait_begin();
            if (!atomic_load(&f->handle->interrupted) && claim_payload_wait()) {
                flush_ready = !take_gate || !namespace_node(f->node, 0, 1);
                if (flush_ready) {
                    unsigned depth = state_drop();
                    waiting_begin();
                    int e = operation_lock(&f->node->operation_mutex);
                    state_restore(depth);
                    waiting_end();
                    locked_operation = !e;
                    flush_ready = !e && !operation_abandoned();
                }
            }
            close_wait_end();
        }
        if (!current_request || !flush_ready) {
            f->handle->deferred_flush = 1;
            if (current_request)
                result = -EAGAIN;
            if (take_gate)
                namespace_leave();
        } else {
            struct qf_request r = f->opener;
            struct _client_info *info = NULL;
            (void)request(ctp, base->ioflag, &r, &info);
            result = qf_flush(&r, f->node->path, &f->handle->fi);
            if (!result)
                f->handle->deferred_flush = 0;
            if (info)
                iofunc_client_info_ext_free(&info);
            if (take_gate)
                namespace_leave();
        }
        if (locked_operation)
            operation_unlock(&f->node->operation_mutex);
    }
    int e = iofunc_close_dup_default(ctp, msg, base);
    return e ? e : result < 0 ? -result : 0;
}

static int io_mmap(resmgr_context_t *ctp, io_mmap_t *msg, iofunc_ocb_t *base)
{
    if (!S_ISREG(base->attr->mode))
        return ENODEV;
    unsigned prot = msg->i.prot, required = msg->i.required_prot;
    int saved = base->ioflag;
    /* Only the authenticated memory manager may borrow read access to map an
       execute-only OCB. Keep the actual OCB identity for the helper's mapping. */
    if ((saved & _IO_FLAG_EX) && ctp->info.pid == SYSMGR_PID && ctp->info.nd == ND_LOCAL_NODE)
        base->ioflag |= _IO_FLAG_RD;
    struct open_file *previous = clone_source;
    clone_source = (struct open_file *)base;
    int result = iofunc_mmap_default(ctp, msg, base);
    clone_source = previous;
    base->ioflag = saved;
    if (trace_messages)
        fprintf(stderr,
                "QFuse mmap prot=%x required=%x ioflag=%x mode=%o mount=%x result=%d caller=%d\n",
                prot, required, base->ioflag, base->attr->mode, base->attr->mount->flags, result,
                ctp->info.pid);
    return result;
}

static int io_openfd(resmgr_context_t *ctp, io_openfd_t *msg, iofunc_ocb_t *base)
{
    /* openfd() makes a handle without an open, so the handles kept back for
     * root are kept back here too. The memory manager is exempt. */
    if (!(ctp->info.pid == SYSMGR_PID && ctp->info.nd == ND_LOCAL_NODE) &&
        server.physical_ocbs >= OCB_LIMIT - OCB_ROOT_RESERVE) {
        struct _client_info *info = NULL;
        int e = iofunc_client_info_ext(ctp, 0, &info, IOFUNC_CLIENTINFO_GETGROUPS);
        if (e)
            return e;
        int ordinary = info->cred.euid != 0;
        iofunc_client_info_ext_free(&info);
        if (ordinary)
            return EMFILE;
    }
    struct open_file *previous = clone_source;
    clone_source = (struct open_file *)base;
    int result = iofunc_openfd_default(ctp, msg, base);
    clone_source = previous;
    return result;
}
