/* SPDX-License-Identifier: MIT */
#include <sys/mount.h>
#include <qfuse/control.h>
#include <fcntl.h>
#include <sys/neutrino.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
static void give_up(int n)
{
    (void)n;
}
int main(int argc, char **argv)
{
    int force = argc == 3 && (!strcmp(argv[1], "-f") || !strcmp(argv[1], "--force"));
    const char *path = force ? argv[2] : argc == 2 ? argv[1] : NULL;
    if (!path || path[0] != '/' || !path[1]) {
        fprintf(stderr, "Usage: qfuse-unmount [-f] /absolute/mountpoint\n"
                        "  -f closes active filesystem handles; clients may receive I/O errors.\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "qfuse-unmount: root is required\n");
        return 1;
    }
    /* Identify the mount with an open that asks for no access, as stat()
     * does (QNX sends access mode 3 as no access). QFuse gives such an open no
     * filesystem handle, so neither the handle limit nor a filesystem's open
     * callback stands in the way. The alarm bounds the wait if the filesystem
     * is stuck answering the lookup. */
    signal(SIGALRM, give_up);
    alarm(5);
    int fd = open(path, O_ACCMODE | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        alarm(0);
        perror("qfuse-unmount");
        if (e == EINTR || e == EAGAIN)
            fprintf(stderr, "qfuse-unmount: the mount did not answer; if its filesystem is "
                            "stuck, qfuse-mount stop --force ends it\n");
        return 1;
    }
    if (getenv("QFUSE_TRACE")) {
        struct _server_info target;
        if (ConnectServerInfo(0, fd, &target) != -1)
            fprintf(stderr, "unmount control fd=%d server=%d\n", fd, target.pid);
    }
    struct qfuse_mount_info info = {0};
    int status = devctl(fd, QFUSE_CONTROL_GET_INFO, &info, sizeof(info), NULL);
    close(fd);
    alarm(0);
    if (status || info.magic != QFUSE_CONTROL_MAGIC || info.version != 1 ||
        !memchr(info.mountpoint, 0, sizeof(info.mountpoint)) || strcmp(info.mountpoint, path)) {
        fprintf(stderr,
                "qfuse-unmount: path is not a QFuse mount root (status=%d magic=%x version=%u)\n",
                status, info.magic, info.version);
        return 1;
    }
    if (umount(path, force ? _MOUNT_FORCE : 0)) {
        int e = errno;
        perror("qfuse-unmount");
        if (e == ETXTBSY)
            fprintf(stderr, "qfuse-unmount: only a program that was run from this mount is still "
                            "held, by the system's memory manager; if it is no longer running, "
                            "use -f\n");
        return 1;
    }
    return 0;
}
