/* SPDX-License-Identifier: MIT
 * Root-only background launcher. Control uses a separate native channel, never
 * opens the mounted tree, and verifies both kernel peer PID and instance nonce.
 */
#include <qfuse/admin.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/netmgr.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#define PATH_SIZE 4097
#define RECORD_MAGIC UINT32_C(0x51464d31)
struct mount_record {
    uint32_t magic, version, pid, channel;
    unsigned char instance[16];
    char mount[PATH_SIZE];
};
static pid_t starting_child, supervised_child;
static char starting_record[PATH_SIZE];
static volatile sig_atomic_t interrupted;
static mode_t child_umask;
static void note_signal(int n)
{
    interrupted = n;
}
static void fail(const char *message)
{
    fprintf(stderr, "qfuse-mount: %s: %s\n", message, strerror(errno));
    exit(1);
}
static uint64_t now(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        fail("clock");
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static void pause_short(void)
{
    struct timespec t = {0, 50000000};
    nanosleep(&t, NULL);
}
#define ACTION_WAIT_NS 2000000000ULL
static void pause_brief(void)
{
    struct timespec t = {0, 10000000};
    nanosleep(&t, NULL);
}
static int clean_absolute(const char *p)
{
    if (!p || p[0] != '/' || !p[1] || strlen(p) >= PATH_SIZE)
        return 0;
    for (const unsigned char *c = (const unsigned char *)p; *c; c++)
        if (*c < 32 || *c == 127)
            return 0;
    const char *s = p + 1;
    for (;;) {
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (!n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
            return 0;
        if (!e)
            return 1;
        s = e + 1;
    }
}
static int beneath(const char *p, const char *root)
{
    size_t n = strlen(root);
    return !strncmp(p, root, n) && (!p[n] || p[n] == '/');
}
static void private_directory(const char *path)
{
    char p[PATH_SIZE];
    strcpy(p, path);
    for (char *c = p + 1;; c++) {
        if (*c && *c != '/')
            continue;
        char saved = *c;
        *c = 0;
        struct stat st;
        if (lstat(p, &st)) {
            if (errno != ENOENT || mkdir(p, 0700) || lstat(p, &st))
                fail("create state directory");
        }
        if (!S_ISDIR(st.st_mode) || st.st_uid != 0 ||
            ((st.st_mode & 0022) && !(st.st_mode & S_ISVTX))) {
            errno = EPERM;
            fail("state directory ancestors must be trusted root-owned directories");
        }
        *c = saved;
        if (!saved)
            break;
    }
    struct stat st;
    if (lstat(path, &st) || st.st_mode & 0077) {
        errno = EPERM;
        fail("state directory must have mode 0700");
    }
}
static void paths(const char *mount, char record[PATH_SIZE], char lock[PATH_SIZE],
                  char log[PATH_SIZE])
{
    const char *dir = getenv("QFUSE_STATE_DIR");
    if (!dir)
        dir = "/data/qfuse/run";
    if (!clean_absolute(dir) || beneath(dir, mount)) {
        errno = EINVAL;
        fail("state storage must be outside the mount");
    }
    private_directory(dir);
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)mount; *p; p++)
        h = (h ^ *p) * UINT64_C(1099511628211);
    int a = snprintf(record, PATH_SIZE, "%s/%016" PRIx64 ".state", dir, h),
        b = snprintf(lock, PATH_SIZE, "%s/%016" PRIx64 ".lock", dir, h),
        c = snprintf(log, PATH_SIZE, "%s/%016" PRIx64 ".log", dir, h);
    if (a >= PATH_SIZE || b >= PATH_SIZE || c >= PATH_SIZE) {
        errno = ENAMETOOLONG;
        fail("state path");
    }
}
/* Companion files beside a mount's state record: "<hash>.super" names a live
 * supervisor and its restart count; "<hash>.stop" tells it a stop was asked for;
 * "<hash>.check" keeps the output of the last check before a restart, and
 * "<hash>.held" its status when that check failed and nothing was restarted. */
static void companion(const char *record, const char *suffix, char out[PATH_SIZE])
{
    size_t n = strlen(record);
    if (n < 6 || n - 6 + strlen(suffix) >= PATH_SIZE) {
        errno = ENAMETOOLONG;
        fail("state path");
    }
    memcpy(out, record, n - 6);
    strcpy(out + n - 6, suffix);
}
static int secure_open(const char *path, int flags)
{
    int fd = open(path, (flags & ~O_TRUNC) | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd == -1)
        return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077) ||
        st.st_nlink != 1) {
        int e = EPERM;
        close(fd);
        errno = e;
        return -1;
    }
    if ((flags & O_TRUNC) && ftruncate(fd, 0)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}
static int lock_record(const char *path)
{
    int fd = secure_open(path, O_RDWR | O_CREAT);
    if (fd == -1)
        fail("open state lock");
    struct flock lock = {0};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    /* Another action, such as a supervised restart, usually ends within a moment. */
    uint64_t end = now() + ACTION_WAIT_NS;
    while (fcntl(fd, F_SETLK, &lock) == -1) {
        if ((errno != EAGAIN && errno != EACCES) || now() >= end) {
            int e = errno;
            close(fd);
            errno = e;
            fail("another mount action is in progress");
        }
        pause_brief();
    }
    return fd;
}
/* Whether another process holds the action lock: a start or stop is under way. */
static int action_in_progress(const char *path)
{
    int fd = secure_open(path, O_RDWR);
    if (fd == -1)
        return 0;
    struct flock lock = {0};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    int busy = !fcntl(fd, F_GETLK, &lock) && lock.l_type != F_UNLCK;
    close(fd);
    return busy;
}
static int read_record(const char *path, const char *mount, struct mount_record *r)
{
    int fd = secure_open(path, O_RDONLY);
    if (fd == -1)
        return -1;
    ssize_t n = read(fd, r, sizeof(*r));
    close(fd);
    if (n != sizeof(*r) || r->magic != RECORD_MAGIC || r->version != 1 || !r->pid ||
        !memchr(r->mount, 0, sizeof(r->mount)) || strcmp(r->mount, mount)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}
static int control(const struct mount_record *r, unsigned command, unsigned flags,
                   struct qfuse_admin_status *status, int verify_nonce)
{
    int coid = ConnectAttach(ND_LOCAL_NODE, r->pid, r->channel, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1)
        return -1;
    struct _server_info peer;
    if (ConnectServerInfo(0, coid, &peer) == -1 || peer.pid != (pid_t)r->pid ||
        peer.chid != (int)r->channel) {
        ConnectDetach(coid);
        errno = ESTALE;
        return -1;
    }
    struct qfuse_admin_request request;
    memset(&request, 0, sizeof(request));
    request.magic = QFUSE_ADMIN_MAGIC;
    request.version = QFUSE_ADMIN_VERSION;
    request.command = command;
    request.flags = flags;
    memcpy(request.instance, r->instance, sizeof(request.instance));
    memset(status, 0, sizeof(*status));
    uint64_t timeout = 1000000000ULL;
    if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout,
                     NULL) == -1) {
        ConnectDetach(coid);
        return -1;
    }
    int result = MsgSend(coid, &request, sizeof(request), status, sizeof(*status));
    int e = errno;
    ConnectDetach(coid);
    if (result == -1) {
        errno = e;
        return -1;
    }
    if (status->magic != QFUSE_ADMIN_MAGIC || status->version != QFUSE_ADMIN_VERSION ||
        status->size != sizeof(*status) || status->pid != r->pid || status->channel != r->channel ||
        !memchr(status->mountpoint, 0, sizeof(status->mountpoint)) ||
        strcmp(status->mountpoint, r->mount) ||
        (verify_nonce && memcmp(status->instance, r->instance, sizeof(r->instance)))) {
        errno = ESTALE;
        return -1;
    }
    return 0;
}
static const char *phase_name(unsigned phase)
{
    switch (phase) {
    case QFUSE_ADMIN_STAGING:
        return "starting";
    case QFUSE_ADMIN_SERVING:
        return "ready";
    case QFUSE_ADMIN_STOPPING:
        return "stopping";
    default:
        return "failed";
    }
}
static void print_status(const struct qfuse_admin_status *s)
{
    printf("%s: %s (pid %u)\n", s->mountpoint, phase_name(s->phase), s->pid);
    printf("Operations: %u/%u; cancelled waits: %u; deferred cleanup: %u\n", s->active_operations,
           s->operation_limit, s->cancelled_waits, s->cleanup_pending);
}
static char restarting_record[PATH_SIZE];
#include "slog.inc"
static const char *supervised_mount = "";
static void note_held(const char *record, const char *reason);
static void companion(const char *record, const char *suffix, char out[PATH_SIZE]);
static void cleanup_start(void)
{
    /* A supervisor whose restart attempt failed leaves the reason behind and
     * no longer claims to be supervising. */
    if (restarting_record[0]) {
        char super[PATH_SIZE];
        note_held(restarting_record, "it could not be started again; see the mount log");
        qf_log(SLOG2_ERROR, "%s: could not be started again; the mount stays down", supervised_mount);
        companion(restarting_record, ".super", super);
        unlink(super);
        restarting_record[0] = 0;
    }
    if (starting_child > 0) {
        pid_t group = getpgid(starting_child);
        if (group == starting_child)
            kill(-group, SIGKILL);
        else
            kill(starting_child, SIGKILL);
        while (waitpid(starting_child, NULL, 0) == -1 && errno == EINTR) {
        }
        starting_child = 0;
    }
    if (starting_record[0])
        unlink(starting_record);
}
static int all_zero(const unsigned char *p, size_t n)
{
    unsigned value = 0;
    while (n--)
        value |= *p++;
    return !value;
}
static void save_record(int fd, const struct mount_record *r)
{
    if (pwrite(fd, r, sizeof(*r), 0) != sizeof(*r) || ftruncate(fd, sizeof(*r)) || fsync(fd))
        fail("write mount state");
}
/* Returns the supervisor's PID and restart count, or 0 if none is alive. */
static pid_t supervisor_of(const char *record, unsigned *restarts)
{
    char path[PATH_SIZE], text[64] = {0};
    companion(record, ".super", path);
    int fd = secure_open(path, O_RDONLY);
    if (fd == -1)
        return 0;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    long pid = 0;
    unsigned count = 0;
    if (n <= 0 || sscanf(text, "%ld %u", &pid, &count) != 2 || pid <= 1 || kill((pid_t)pid, 0))
        return 0;
    if (restarts)
        *restarts = count;
    return (pid_t)pid;
}
static void note_supervisor(const char *record, unsigned restarts)
{
    char path[PATH_SIZE], text[64];
    companion(record, ".super", path);
    int fd = secure_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd == -1)
        return;
    int n = snprintf(text, sizeof(text), "%ld %u\n", (long)getpid(), restarts);
    if (write(fd, text, (size_t)n) != n)
        unlink(path);
    close(fd);
}
/* The administrator's check before a restart, run by the shell in its own
 * process group with its output kept beside the mount state. Returns its exit
 * status, 128 plus the signal that ended it, or -1 if a stop was asked for
 * while it ran, in which case the check has been killed. */
static int run_check(const char *record, const char *check, const char *marker)
{
    char out[PATH_SIZE];
    companion(record, ".check", out);
    pid_t pid = fork();
    if (pid == -1)
        return 127;
    if (!pid) {
        setpgid(0, 0);
        int fd = secure_open(out, O_WRONLY | O_CREAT | O_TRUNC);
        if (fd == -1)
            _exit(127);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        umask(child_umask);
        execl("/bin/sh", "sh", "-c", check, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    int status, stopped = 0;
    for (;;) {
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid)
            break;
        if (done == -1 && errno != EINTR)
            return 127;
        struct stat st;
        if (!stopped && !lstat(marker, &st)) {
            stopped = 1;
            kill(-pid, SIGKILL);
        }
        pause_short();
    }
    if (stopped)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
/* Why a supervised mount was left down, for `status`. */
static void note_held(const char *record, const char *reason)
{
    char path[PATH_SIZE];
    companion(record, ".held", path);
    int fd = secure_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd == -1)
        return;
    size_t n = strlen(reason);
    if (write(fd, reason, n) != (ssize_t)n)
        unlink(path);
    close(fd);
}
/* Was this mount left down by its supervisor? Copies the reason. */
static int held(const char *record, char reason[160])
{
    char path[PATH_SIZE];
    companion(record, ".held", path);
    int fd = secure_open(path, O_RDONLY);
    if (fd == -1)
        return 0;
    ssize_t n = read(fd, reason, 159);
    close(fd);
    if (n <= 0)
        return 0;
    reason[n] = 0;
    return 1;
}
static int start_mount(const char *mount, char **command, unsigned timeout)
{
    if (beneath(mount, "/dev") || beneath(mount, "/proc") || beneath(mount, "/system") ||
        !strcmp(mount, "/data")) {
        errno = EINVAL;
        fail("choose a dedicated data mount directory");
    }
    char record[PATH_SIZE], lock[PATH_SIZE], log[PATH_SIZE];
    paths(mount, record, lock, log);
    int locked = lock_record(lock);
    /* A supervised restart that a stop overtook while it waited for the lock
     * ends here, as it would have before the check. */
    if (restarting_record[0]) {
        char stop[PATH_SIZE], super[PATH_SIZE];
        struct stat st;
        companion(record, ".stop", stop);
        if (!lstat(stop, &st)) {
            qf_log(SLOG2_INFO, "%s: stop requested while it was down; not restarting", mount);
            companion(record, ".super", super);
            unlink(record);
            unlink(stop);
            unlink(super);
            restarting_record[0] = 0;
            _exit(0);
        }
    }
    struct mount_record old;
    struct qfuse_admin_status status;
    if (!read_record(record, mount, &old)) {
        if (!control(&old, QFUSE_ADMIN_STATUS, 0, &status,
                     !all_zero(old.instance, sizeof(old.instance)))) {
            print_status(&status);
            close(locked);
            errno = EEXIST;
            fail("mount already managed");
        }
        /* ESTALE: the recorded process and channel now belong to something
         * that is not this mount's instance, so the recorded instance is gone. */
        if (errno != ENOENT && errno != ESRCH && errno != ECONNRESET && errno != ESTALE)
            fail("existing instance is unavailable; refusing replacement");
    } else if (errno != ENOENT)
        fail("invalid mount state; inspect it before replacing");
    struct stat st;
    if (lstat(mount, &st)) {
        if (errno != ENOENT || mkdir(mount, 0700))
            fail("create mount directory");
    } else if (!S_ISDIR(st.st_mode)) {
        errno = EINVAL;
        fail("mount directory must not be a symlink or file");
    }
    int fd = secure_open(record, O_RDWR | O_CREAT | O_TRUNC);
    if (fd == -1)
        fail("open mount state");
    strcpy(starting_record, record);
    int output = secure_open(log, O_WRONLY | O_CREAT | O_TRUNC);
    if (output == -1)
        fail("open private mount log");
    int adverts[2];
    if (pipe(adverts) || fcntl(adverts[0], F_SETFL, O_NONBLOCK))
        fail("startup channel");
    pid_t child = fork();
    if (child == -1)
        fail("fork");
    if (!child) {
        umask(child_umask);
        close(adverts[0]);
        char descriptor[32];
        snprintf(descriptor, sizeof(descriptor), "%d", adverts[1]);
        setenv("QFUSE_ADMIN_FD", descriptor, 1);
        if (setsid() == -1)
            _exit(126);
        int input = open("/dev/null", O_RDONLY);
        if (input != -1) {
            dup2(input, STDIN_FILENO);
            close(input);
        }
        dup2(output, STDOUT_FILENO);
        dup2(output, STDERR_FILENO);
        close(output);
        execvp(command[0], command);
        _exit(127);
    }
    close(adverts[1]);
    close(output);
    starting_child = child;
    strcpy(starting_record, record);
    struct mount_record r;
    memset(&r, 0, sizeof(r));
    r.magic = RECORD_MAGIC;
    r.version = 1;
    r.pid = child;
    strcpy(r.mount, mount);
    save_record(fd, &r);
    struct qfuse_admin_advert advert;
    size_t got = 0;
    int discovered = 0;
    printf("Starting background filesystem at %s...\n", mount);
    uint64_t end = now() + (uint64_t)timeout * 1000000000ULL;
    while (now() < end && !interrupted) {
        int code;
        pid_t exited = waitpid(child, &code, WNOHANG);
        if (exited == child) {
            starting_child = 0;
            fprintf(stderr, "qfuse-mount: filesystem exited; see %s\n", log);
            close(fd);
            close(locked);
            return 1;
        }
        if (exited == -1)
            fail("waitpid");
        if (!discovered) {
            ssize_t n = read(adverts[0], (char *)&advert + got, sizeof(advert) - got);
            if (n > 0)
                got += (size_t)n;
            if (got == sizeof(advert)) {
                if (advert.magic != QFUSE_ADMIN_MAGIC || advert.version != QFUSE_ADMIN_VERSION ||
                    advert.pid != (uint32_t)child || !advert.channel ||
                    all_zero(advert.instance, sizeof(advert.instance))) {
                    errno = EPROTO;
                    fail("invalid startup identity");
                }
                r.channel = advert.channel;
                memcpy(r.instance, advert.instance, sizeof(r.instance));
                save_record(fd, &r);
                discovered = 1;
                close(adverts[0]);
            }
        }
        if (discovered && !control(&r, QFUSE_ADMIN_STATUS, 0, &status, 1) &&
            status.phase == QFUSE_ADMIN_SERVING) {
            memcpy(r.instance, status.instance, sizeof(r.instance));
            save_record(fd, &r);
            supervised_child = child;
            starting_child = 0;
            starting_record[0] = 0;
            close(fd);
            close(locked);
            print_status(&status);
            return 0;
        }
        pause_short();
    }
    close(fd);
    close(locked);
    errno = interrupted ? EINTR : ETIMEDOUT;
    fail("startup did not become ready");
    return 1;
}
static int manage(const char *action, const char *mount, int force)
{
    char record[PATH_SIZE], lock[PATH_SIZE], log[PATH_SIZE];
    paths(mount, record, lock, log);
    int locked = -1;
    if (!strcmp(action, "stop"))
        locked = lock_record(lock);
    struct mount_record r;
    /* While another action rewrites the record, such as a supervised restart,
     * it is briefly empty or carries no instance yet. Wait for that to settle. */
    int unreadable, starting;
    for (uint64_t end = now() + ACTION_WAIT_NS;;) {
        unreadable = read_record(record, mount, &r);
        int e = errno;
        starting = !unreadable && all_zero(r.instance, sizeof(r.instance));
        if ((!unreadable && !starting) || !action_in_progress(lock) || now() >= end) {
            errno = e;
            break;
        }
        pause_brief();
    }
    if (unreadable) {
        /* No instance is recorded. A supervisor that gave up says why. */
        int e = errno;
        char note[PATH_SIZE], reason[160];
        if (held(record, reason)) {
            companion(record, ".check", note);
            if (strcmp(action, "stop")) {
                printf("%s: down, not restarted: %s\n", mount, reason);
                return 3;
            }
            unlink(note);
            companion(record, ".held", note);
            unlink(note);
            close(locked);
            printf("Cleared %s: it was down and had not been restarted\n", mount);
            return 0;
        }
        errno = e;
        fail("no valid managed mount");
    }
    if (starting) {
        if (action_in_progress(lock)) {
            errno = EAGAIN;
            fail("the mount is still starting");
        }
        errno = ESTALE;
        fail("startup state was interrupted; inspect the process before adopting it");
    }
    struct qfuse_admin_status status;
    unsigned restarts = 0;
    pid_t supervisor = supervisor_of(record, &restarts);
    if (control(&r, QFUSE_ADMIN_STATUS, 0, &status, 1)) {
        int e = errno, stopping = !strcmp(action, "stop");
        char note[PATH_SIZE], reason[160];
        if (supervisor) {
            /* The filesystem is down and its supervisor is between a death
             * and a restart, for instance running its check. */
            if (!stopping) {
                printf("%s: down, restart pending (supervisor pid %ld)\n", mount,
                       (long)supervisor);
                return 3;
            }
            companion(record, ".stop", note);
            int m = secure_open(note, O_WRONLY | O_CREAT | O_TRUNC);
            if (m == -1)
                fail("record stop request");
            close(m);
            /* The supervisor ends any check it is running and removes the
             * mount's state; wait for it so that "stopped" is true. Let go of
             * the lock first: a supervisor about to restart takes it, then
             * sees the stop request and leaves. */
            close(locked);
            locked = -1;
            for (uint64_t end = now() + 5000000000ULL; now() < end && !kill(supervisor, 0);)
                pause_short();
            if (!kill(supervisor, 0)) {
                errno = ETIMEDOUT;
                fail("stop recorded, but the supervisor has not finished yet");
            }
            printf("Stopped %s: it was down and will not be restarted\n", mount);
            return 0;
        }
        if (held(record, reason)) {
            companion(record, ".check", note);
            if (!stopping) {
                printf("%s: down, not restarted: %s\n", mount, reason);
                struct stat st;
                if (!lstat(note, &st))
                    printf("Check output: %s\n", note);
                return 3;
            }
            unlink(note);
            companion(record, ".held", note);
            unlink(note);
            unlink(record);
            close(locked);
            printf("Cleared %s: it was down and had not been restarted\n", mount);
            return 0;
        }
        errno = e;
        fail("instance unavailable or changed");
    }
    if (!strcmp(action, "status")) {
        print_status(&status);
        if (supervisor)
            printf("Supervised: restarts after abnormal exit; restarted %u time(s)\n", restarts);
        return 0;
    }
    /* Tell a supervisor that the coming exit is intended. */
    char marker[PATH_SIZE];
    companion(record, ".stop", marker);
    if (supervisor) {
        int m = secure_open(marker, O_WRONLY | O_CREAT | O_TRUNC);
        if (m == -1)
            fail("record stop request");
        close(m);
    }
    unsigned flags = force ? QFUSE_ADMIN_FORCE : 0;
    if (control(&r, QFUSE_ADMIN_STOP, flags, &status, 1)) {
        int e = errno;
        if (supervisor)
            unlink(marker);
        errno = e;
        if (e == ETXTBSY)
            fail("stop refused: only a program that was run from this mount is still held, by "
                 "the system's memory manager. If it is no longer running, use --force");
        fail("stop refused (close files or use --force)");
    }
    uint64_t end = now() + 3000000000ULL;
    while (now() < end && !interrupted) {
        if (control(&r, QFUSE_ADMIN_STATUS, 0, &status, 1)) {
            if (errno == ENOENT || errno == ESRCH || errno == ECONNRESET) {
                unlink(record);
                close(locked);
                printf("Stopped %s\n", mount);
                return 0;
            }
            if (errno == ESTALE)
                fail("instance changed during shutdown");
        }
        pause_short();
    }
    if (!force) {
        close(locked);
        errno = EBUSY;
        fail("shutdown pending; use stop --force for a stalled callback");
    }
    if (control(&r, QFUSE_ADMIN_KILL, status.group_leader ? QFUSE_ADMIN_GROUP : 0, &status, 1))
        fail("force stop refused");
    end = now() + 2000000000ULL;
    while (now() < end) {
        if (control(&r, QFUSE_ADMIN_STATUS, 0, &status, 1) &&
            (errno == ENOENT || errno == ESRCH || errno == ECONNRESET || errno == ESTALE)) {
            unlink(record);
            close(locked);
            printf("Stopped %s (forced)\n", mount);
            return 0;
        }
        pause_short();
    }
    close(locked);
    errno = ETIMEDOUT;
    fail("force stop requested but process disappearance is unconfirmed; state retained");
    return 1;
}
/* Stay behind as the filesystem's parent. An exit that was not requested
 * through `stop`, and was not a clean exit, starts the filesystem again. */
static void supervise(const char *mount, char **command, unsigned timeout, int ready_fd,
                      const char *check)
{
    char record[PATH_SIZE], lock[PATH_SIZE], log[PATH_SIZE], marker[PATH_SIZE], super[PATH_SIZE];
    char held_note[PATH_SIZE];
    paths(mount, record, lock, log);
    companion(record, ".stop", marker);
    companion(record, ".super", super);
    companion(record, ".held", held_note);
    unlink(marker);
    unlink(held_note);
    unsigned restarts = 0, recent = 0;
    uint64_t window = now(), ended = 0;
    supervised_mount = mount;
    qf_log_open("qfuse");
    for (;;) {
        /* exit(), not _exit(): the cleanup handler removes the half-written
         * state and, for a restart, records why the mount is down. */
        if (start_mount(mount, command, timeout))
            exit(1);
        restarting_record[0] = 0;
        pid_t child = supervised_child;
        if (restarts)
            qf_log(SLOG2_NOTICE, "%s: served again by pid %d, %llu ms after the old process ended (restart %u)",
                   mount, (int)child, (unsigned long long)((now() - ended) / 1000000ULL), restarts);
        else
            qf_log(SLOG2_INFO, "%s: served by pid %d, supervised%s", mount, (int)child,
                   check ? ", with a check before each restart" : "");
        note_supervisor(record, restarts);
        if (ready_fd != -1) {
            if (write(ready_fd, "1", 1) != 1)
                _exit(1);
            close(ready_fd);
            ready_fd = -1;
            int quiet = open("/dev/null", O_RDWR);
            if (quiet != -1) {
                dup2(quiet, STDIN_FILENO);
                dup2(quiet, STDOUT_FILENO);
                dup2(quiet, STDERR_FILENO);
                if (quiet > STDERR_FILENO)
                    close(quiet);
            }
        }
        int status;
        while (waitpid(child, &status, 0) == -1 && errno == EINTR) {
        }
        ended = now();
        struct stat st;
        int requested = !lstat(marker, &st);
        if (requested || (WIFEXITED(status) && !WEXITSTATUS(status))) {
            qf_log(SLOG2_INFO, "%s: pid %d ended %s; not restarting", mount, (int)child,
                   requested ? "after a requested stop" : "normally");
            unlink(marker);
            unlink(super);
            _exit(0);
        }
        if (WIFSIGNALED(status))
            qf_log(SLOG2_WARNING, "%s: pid %d was ended by signal %d", mount, (int)child,
                   WTERMSIG(status));
        else
            qf_log(SLOG2_WARNING, "%s: pid %d exited with status %d", mount, (int)child,
                   WEXITSTATUS(status));
        /* Five abnormal exits within a minute mean it cannot stay up. */
        if (now() - window > 60000000000ULL) {
            window = now();
            recent = 0;
        }
        if (++recent > 5) {
            note_held(record, "it exited abnormally more than five times within a minute");
            qf_log(SLOG2_ERROR, "%s: ended abnormally more than five times within a minute; the mount stays down", mount);
            unlink(super);
            _exit(1);
        }
        /* A filesystem that died may have left its storage inconsistent. The
         * check decides whether it is served again: a filesystem check for a
         * disk format, for example. A failing check leaves the mount down. */
        uint64_t checking = now();
        int failed = check ? run_check(record, check, marker) : 0;
        if (!failed)
            pause_short();
        /* A stop may have been asked for while the filesystem was down. */
        if (!lstat(marker, &st)) {
            qf_log(SLOG2_INFO, "%s: stop requested while it was down; not restarting", mount);
            unlink(record);
            unlink(marker);
            unlink(super);
            _exit(0);
        }
        if (failed) {
            char reason[160];
            snprintf(reason, sizeof(reason), "the check before restart failed (status %d)",
                     failed);
            note_held(record, reason);
            qf_log(SLOG2_ERROR, "%s: check before restart failed (status %d) after %llu ms; the mount stays down",
                   mount, failed, (unsigned long long)((now() - checking) / 1000000ULL));
            unlink(super);
            _exit(1);
        }
        if (check)
            qf_log(SLOG2_INFO, "%s: check before restart passed after %llu ms", mount,
                   (unsigned long long)((now() - checking) / 1000000ULL));
        restarts++;
        /* From here a failure to start is a failed restart; say so in status. */
        strcpy(restarting_record, record);
    }
}
/* The SDK build installs SSHFS as qfuse-sshfs beside qfuse-mount; the apk
 * package installs it as sshfs. Look beside this program first, then on
 * PATH, for either name. */
static int find_sshfs(const char *self, char *binary)
{
    static const char *const names[] = {"qfuse-sshfs", "sshfs"};
    const char *slash = strrchr(self, '/');
    for (int i = 0; slash && i < 2; i++) {
        if (snprintf(binary, PATH_SIZE, "%.*s/%s", (int)(slash - self), self, names[i]) <
                PATH_SIZE &&
            !access(binary, X_OK))
            return 1;
    }
    const char *search = getenv("PATH");
    for (int i = 0; search && i < 2; i++)
        for (const char *dir = search; *dir;) {
            size_t length = strcspn(dir, ":");
            if (length && snprintf(binary, PATH_SIZE, "%.*s/%s", (int)length, dir, names[i]) <
                              PATH_SIZE &&
                binary[0] == '/' && !access(binary, X_OK))
                return 1;
            dir += length + (dir[length] == ':');
        }
    return 0;
}
static int start_supervised(const char *mount, char **command, unsigned timeout,
                            const char *check)
{
    int ready[2];
    if (pipe(ready))
        fail("startup channel");
    fflush(stdout);
    pid_t supervisor = fork();
    if (supervisor == -1)
        fail("fork");
    if (!supervisor) {
        close(ready[0]);
        if (setsid() == -1)
            _exit(126);
        supervise(mount, command, timeout, ready[1], check);
        _exit(1);
    }
    close(ready[1]);
    char ok = 0;
    ssize_t n;
    while ((n = read(ready[0], &ok, 1)) == -1 && errno == EINTR) {
    }
    close(ready[0]);
    if (n == 1 && ok == '1')
        return 0;
    int status;
    while (waitpid(supervisor, &status, 0) == -1 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) ? WEXITSTATUS(status) : 1;
}
/* The filesystem process reads the ceiling from its environment, and so does
 * every restart of it by the supervisor. */
static int priority_ceiling(const char *text)
{
    char *end;
    long value = strtol(text, &end, 10);
    if (!*text || *end || value < 1 || value > sched_get_priority_max(SCHED_RR))
        return 0;
    return !setenv("QFUSE_MAX_PRIORITY", text, 1);
}
/* Whole seconds from 1 to 3600. */
static int cache_seconds(const char *text)
{
    char *end;
    long value = strtol(text, &end, 10);
    return *text && !*end && value >= 1 && value <= 3600;
}
static int client_deadline(const char *text)
{
    char *end;
    long priority = strtol(text, &end, 10), ms = 0;
    if (*end == ':' && end[1])
        ms = strtol(end + 1, &end, 10);
    if (*end || priority < 1 || priority > sched_get_priority_max(SCHED_RR) || ms < 1 ||
        ms > 3600000)
        return 0;
    return !setenv("QFUSE_DEADLINE", text, 1);
}
static void usage(void)
{
    fputs("Usage:\n  qfuse-mount sshfs [--max-priority P] [--deadline P:MS] [--cache S] [--restart]\n"
          "      [--allow-other] [-F config] [--rw] REMOTE MOUNT\n"
          "  qfuse-mount start [--max-priority P] [--deadline P:MS] [--restart [--check COMMAND]]\n"
          "      MOUNT -- PROGRAM ARG...\n"
          "  qfuse-mount status MOUNT\n  qfuse-mount stop [--force] MOUNT\n"
          "--restart keeps a supervisor that starts the filesystem again after an abnormal exit.\n"
          "--check runs COMMAND with sh before each restart; if it fails, the mount stays down.\n"
          "--max-priority runs the filesystem's callbacks at the client's priority, but never above P.\n"
          "--deadline answers clients at priority P or above with ETIMEDOUT after MS milliseconds.\n"
          "--cache keeps file attributes for S seconds unless they are changed through the mount.\n"
          "--allow-other lets users other than root use an sshfs mount, as -o allow_other does.\n",
          stderr);
}
int main(int argc, char **argv)
{
    child_umask = umask(077);
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup_start);
    struct sigaction action = {0};
    action.sa_handler = note_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage();
        return 0;
    }
    if (geteuid() != 0) {
        errno = EPERM;
        fail("root is required");
    }
    if (argc < 3) {
        usage();
        return 2;
    }
    if (!strcmp(argv[1], "status") || !strcmp(argv[1], "stop")) {
        int force = argc == 4 && !strcmp(argv[2], "--force");
        const char *mount = argv[argc - 1];
        if ((argc != 3 && (!force || strcmp(argv[1], "stop"))) || !clean_absolute(mount)) {
            usage();
            return 2;
        }
        return manage(argv[1], mount, force);
    }
    if (!strcmp(argv[1], "start")) {
        int at = 2;
        while (argc > at + 1 &&
               (!strcmp(argv[at], "--max-priority") || !strcmp(argv[at], "--deadline"))) {
            if (!(argv[at][2] == 'm' ? priority_ceiling : client_deadline)(argv[at + 1])) {
                usage();
                return 2;
            }
            at += 2;
        }
        int restart = argc > at && !strcmp(argv[at], "--restart");
        at += restart;
        const char *check = NULL;
        if (restart && argc > at + 1 && !strcmp(argv[at], "--check")) {
            check = argv[at + 1];
            at += 2;
        }
        if (argc < at + 3 || strcmp(argv[at + 1], "--") || !clean_absolute(argv[at]) ||
            (check && !*check)) {
            usage();
            return 2;
        }
        return restart ? start_supervised(argv[at], &argv[at + 2], 20, check)
                       : start_mount(argv[at], &argv[at + 2], 20);
    }
    if (!strcmp(argv[1], "sshfs")) {
        const char *config = NULL, *cache = NULL;
        int rw = 0, restart = 0, shared = 0, i = 2;
        while (i < argc && argv[i][0] == '-') {
            if (!strcmp(argv[i], "--rw")) {
                rw = 1;
                i++;
            } else if (!strcmp(argv[i], "--restart")) {
                restart = 1;
                i++;
            } else if (!strcmp(argv[i], "--allow-other")) {
                shared = 1;
                i++;
            } else if (!strcmp(argv[i], "--max-priority") && i + 1 < argc &&
                       priority_ceiling(argv[i + 1])) {
                i += 2;
            } else if (!strcmp(argv[i], "--deadline") && i + 1 < argc &&
                       client_deadline(argv[i + 1])) {
                i += 2;
            } else if (!strcmp(argv[i], "--cache") && i + 1 < argc && cache_seconds(argv[i + 1])) {
                cache = argv[i + 1];
                i += 2;
            } else if (!strcmp(argv[i], "-F") && i + 1 < argc) {
                config = argv[i + 1];
                i += 2;
            } else {
                usage();
                return 2;
            }
        }
        if (argc - i != 2 || !clean_absolute(argv[i + 1]) || !strchr(argv[i], ':')) {
            usage();
            return 2;
        }
        char binary[PATH_SIZE];
        if (!find_sshfs(argv[0], binary)) {
            errno = ENOENT;
            fail("find qfuse-sshfs or sshfs beside qfuse-mount or on PATH");
        }
        char *command[12];
        int n = 0;
        command[n++] = binary;
        command[n++] = argv[i];
        command[n++] = argv[i + 1];
        command[n++] = "-f";
        if (config) {
            command[n++] = "-F";
            command[n++] = (char *)config;
        }
        char options[128];
        /* Only root may use the mount unless it is shared, as on Linux. */
        snprintf(options, sizeof(options), "%s%s,dir_cache=no,no_readahead,sync_readdir",
                 rw ? "rw" : "ro", shared ? ",allow_other" : "");
        if (cache)
            snprintf(options + strlen(options), sizeof(options) - strlen(options),
                     ",attr_timeout=%s,entry_timeout=%s", cache, cache);
        command[n++] = "-o";
        command[n++] = options;
        command[n] = NULL;
        return restart ? start_supervised(argv[i + 1], command, 20, NULL)
                       : start_mount(argv[i + 1], command, 20);
    }
    usage();
    return 2;
}
