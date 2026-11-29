/* SPDX-License-Identifier: MIT
 * Which callbacks may change the handle that later callbacks see.
 *
 * In libfuse only open, create and opendir set the file handle: readdir and
 * releasedir get a fresh fuse_file_info filled from the handle opendir
 * returned, and the file callbacks get the kernel's per-request copy, so
 * anything a filesystem writes into fi elsewhere is dropped. SSHFS 3.7.7's
 * directory cache relies on that: its readdir replaces fi->fh with the inner
 * handle, and its releasedir expects its own wrapper back. Each callback below
 * checks the handle it was given, then overwrites it.
 *
 * Three more details of what libfuse passes: flush gets fi->flush set; a
 * handle that open marked noflush is never flushed; and once a file is
 * created, later callbacks no longer see O_CREAT or O_EXCL, which the kernel
 * clears when the open completes. Both ways of creating are checked: create,
 * and mknod then open.
 */
#include <qfuse/core.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DIR_FH 100
#define FILE_FH 200
#define SCRIBBLE 0xbad

static int wrong;
static const char *first_wrong;
static int flushes, flush_unflagged, creation_flags_seen;

static void expect(struct fuse_file_info *fi, uint64_t fh, const char *who)
{
    if (fi->fh != fh) {
        if (!wrong)
            first_wrong = who;
        wrong++;
        fprintf(stderr, "%s saw fh %#llx, expected %#llx\n", who, (unsigned long long)fi->fh,
                (unsigned long long)fh);
    }
    fi->fh = SCRIBBLE;
}

static int op_opendir(const char *p, struct fuse_file_info *fi) { (void)p; fi->fh = DIR_FH; return 0; }
static int op_readdir(const char *p, void *buf, fuse_fill_dir_t fill, off_t off, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)p, (void)off, (void)flags;
    expect(fi, DIR_FH, "readdir");
    fill(buf, ".", NULL, 0, 0);
    return 0;
}
static int op_releasedir(const char *p, struct fuse_file_info *fi) { (void)p; expect(fi, DIR_FH, "releasedir"); return 0; }
static int op_open(const char *p, struct fuse_file_info *fi)
{
    fi->fh = FILE_FH;
    if (!strcmp(p, "/nf"))
        fi->noflush = 1;
    return 0;
}
static int op_create(const char *p, mode_t m, struct fuse_file_info *fi) { (void)p, (void)m; fi->fh = FILE_FH; return 0; }
static int op_mknod(const char *p, mode_t m, dev_t d) { (void)p, (void)m, (void)d; return 0; }
static int op_getattr(const char *p, struct stat *st, struct fuse_file_info *fi)
{
    (void)p;
    st->st_mode = S_IFREG | 0644;
    if (fi)
        expect(fi, FILE_FH, "getattr");
    return 0;
}
static int op_read(const char *p, char *b, size_t n, off_t o, struct fuse_file_info *fi)
{
    (void)p, (void)b, (void)o;
    expect(fi, FILE_FH, "read");
    return (int)n;
}
static int op_write(const char *p, const char *b, size_t n, off_t o, struct fuse_file_info *fi)
{
    (void)p, (void)b, (void)o;
    if (fi->flags & (O_CREAT | O_EXCL))
        creation_flags_seen++;
    expect(fi, FILE_FH, "write");
    return (int)n;
}
static int op_truncate(const char *p, off_t s, struct fuse_file_info *fi) { (void)p, (void)s; if (fi) expect(fi, FILE_FH, "truncate"); return 0; }
static int op_chmod(const char *p, mode_t m, struct fuse_file_info *fi) { (void)p, (void)m; if (fi) expect(fi, FILE_FH, "chmod"); return 0; }
static int op_chown(const char *p, uid_t u, gid_t g, struct fuse_file_info *fi) { (void)p, (void)u, (void)g; if (fi) expect(fi, FILE_FH, "chown"); return 0; }
static int op_utimens(const char *p, const struct timespec t[2], struct fuse_file_info *fi) { (void)p, (void)t; if (fi) expect(fi, FILE_FH, "utimens"); return 0; }
static int op_fsync(const char *p, int d, struct fuse_file_info *fi) { (void)p, (void)d; expect(fi, FILE_FH, "fsync"); return 0; }
static int op_flush(const char *p, struct fuse_file_info *fi)
{
    (void)p;
    flushes++;
    if (!fi->flush)
        flush_unflagged++;
    expect(fi, FILE_FH, "flush");
    return 0;
}
static int op_release(const char *p, struct fuse_file_info *fi) { (void)p; expect(fi, FILE_FH, "release"); return 0; }
static int fill(void *buf, const char *name, const struct stat *st, off_t off, enum fuse_fill_dir_flags f)
{
    (void)buf, (void)name, (void)st, (void)off, (void)f;
    return 0;
}

int main(void)
{
    struct fuse_operations ops = {
        .opendir = op_opendir, .readdir = op_readdir, .releasedir = op_releasedir, .open = op_open,
        .getattr = op_getattr, .read = op_read, .write = op_write, .truncate = op_truncate,
        .chmod = op_chmod, .chown = op_chown, .utimens = op_utimens, .fsync = op_fsync,
        .flush = op_flush, .release = op_release,
    };
    struct qf_session s;
    struct qf_request r;
    struct qf_identity who = {0, 0, 1, 0};
    if (qf_session_start(&s, &ops, sizeof(ops), NULL, who) || qf_request_init(&r, &s, who)) {
        puts("FAIL handle scope: could not start a session");
        return 1;
    }
    /* A directory listed twice, then closed: SSHFS's cache pattern. */
    struct fuse_file_info dir = {0};
    int bad_return = qf_opendir(&r, "/", &dir) != 0 || dir.fh != DIR_FH;
    bad_return |= qf_readdir(&r, "/", NULL, fill, 0, &dir, 0) != 0;
    bad_return |= qf_readdir(&r, "/", NULL, fill, 0, &dir, 0) != 0;
    bad_return |= qf_releasedir(&r, "/", &dir) != 0;
    /* A file: every callback that takes a handle, then release. */
    struct fuse_file_info file = {.flags = O_RDWR};
    struct timespec ts[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    struct stat st;
    char b[4];
    bad_return |= qf_open(&r, "/f", &file) != 0 || file.fh != FILE_FH;
    bad_return |= qf_getattr(&r, "/f", &st, &file) != 0;
    bad_return |= qf_read(&r, "/f", b, sizeof(b), 0, &file) != (int)sizeof(b);
    bad_return |= qf_write(&r, "/f", "abcd", 4, 0, &file) != 4;
    bad_return |= qf_truncate(&r, "/f", 0, &file) != 0;
    bad_return |= qf_chmod(&r, "/f", 0600, &file) != 0;
    bad_return |= qf_chown(&r, "/f", 0, 0, &file) != 0;
    bad_return |= qf_utimens(&r, "/f", ts, &file) != 0;
    bad_return |= qf_fsync(&r, "/f", 0, &file) != 0;
    bad_return |= qf_flush(&r, "/f", &file) != 0;
    bad_return |= qf_release(&r, "/f", &file) != 0;
    /* noflush from open: close does not flush. */
    struct fuse_file_info quiet = {.flags = O_RDONLY};
    int before = flushes;
    bad_return |= qf_open(&r, "/nf", &quiet) != 0;
    bad_return |= qf_flush(&r, "/nf", &quiet) != 0;
    int noflush_flushed = flushes != before;
    bad_return |= qf_release(&r, "/nf", &quiet) != 0;
    qf_session_stop(&s);
    /* Creation flags after create, then after mknod and open. */
    for (int way = 0; way < 2; way++) {
        struct fuse_operations c = ops;
        if (way == 0)
            c.create = op_create;
        else
            c.mknod = op_mknod;
        if (qf_session_start(&s, &c, sizeof(c), NULL, who) || qf_request_init(&r, &s, who)) {
            puts("FAIL handle scope: could not start a session");
            return 1;
        }
        struct fuse_file_info made = {.flags = O_RDWR | O_CREAT | O_EXCL};
        bad_return |= qf_create(&r, "/new", 0644, &made) != 0 || made.fh != FILE_FH;
        bad_return |= qf_write(&r, "/new", "ab", 2, 0, &made) != 2;
        bad_return |= qf_release(&r, "/new", &made) != 0;
        qf_session_stop(&s);
    }
    int details = !flush_unflagged && !noflush_flushed && !creation_flags_seen;
    printf("%s file-info details: flush saw fi->flush unset %d time(s); a noflush handle was %sflushed; "
           "callbacks after create saw O_CREAT or O_EXCL %d time(s)\n", details ? "PASS" : "FAIL",
           flush_unflagged, noflush_flushed ? "" : "not ", creation_flags_seen);
    if (wrong || bad_return || !details) {
        printf("FAIL handle scope: %d callback(s) saw a handle another callback had overwritten, first %s%s\n",
               wrong, first_wrong ? first_wrong : "none", bad_return ? "; a call also failed" : "");
        return 1;
    }
    puts("PASS handle scope: only open, create and opendir set the handle; readdir, release and the "
         "other callbacks get a copy, as in libfuse");
    return 0;
}
