/* SPDX-License-Identifier: MIT
 * Test filesystem that uses the processor, as one that decompresses or
 * decrypts would. Every read of a file whose name starts with /work consumes
 * QFUSE_BUSY_WORK_US microseconds of processor time on the callback thread
 * before it answers, and records the scheduling priority it ran at. Clients
 * use one such file each, because reads of one file are served one at a time.
 * A read of a file whose name starts with /stall announces itself on
 * QFUSE_BUSY_NOTIFY_FD and then blocks until a byte arrives on
 * QFUSE_BUSY_RESUME_FD, or for ever when no descriptors were given. Names that
 * start with /stallattr block in getattr instead, and /stallopen in open.
 * /seen reports the lowest and highest priority at which the work ran, and
 * how many reads there were.
 */
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static long work_us = 2000;
static int notify_fd = -1, resume_fd = -1;
static _Atomic int lowest = 1000, highest = -1;
static _Atomic unsigned long calls;
static int stall(void)
{
    char byte = 1;
    if (notify_fd >= 0 && write(notify_fd, &byte, 1) != 1)
        return -EIO;
    if (resume_fd < 0)
        for (;;)
            sleep(60);
    return read(resume_fd, &byte, 1) == 1 ? 0 : -EIO;
}
static int attributes(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    (void)fi;
    if (!strncmp(path, "/stallattr", 10) && stall())
        return -EIO;
    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_nlink = 1;
    if (!strcmp(path, "/")) {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
    } else if (!strncmp(path, "/work", 5) || !strncmp(path, "/stall", 6) || !strcmp(path, "/seen")) {
        st->st_mode = S_IFREG | 0444;
        st->st_size = 64;
    } else
        return -ENOENT;
    return 0;
}
static int64_t thread_cpu_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static int data(const char *path, char *out, size_t size, off_t off, struct fuse_file_info *fi)
{
    (void)fi;
    if (off || !size)
        return 0;
    char value[64];
    int len;
    if (!strncmp(path, "/work", 5)) {
        int policy;
        struct sched_param now;
        if (pthread_getschedparam(pthread_self(), &policy, &now))
            return -EIO;
        int priority = now.sched_curpriority, seen = atomic_load(&lowest);
        while (priority < seen && !atomic_compare_exchange_weak(&lowest, &seen, priority)) {
        }
        seen = atomic_load(&highest);
        while (priority > seen && !atomic_compare_exchange_weak(&highest, &seen, priority)) {
        }
        /* Processor time of this thread only: being preempted does not count. */
        volatile uint32_t sum = 0;
        for (int64_t end = thread_cpu_ns() + work_us * 1000LL; thread_cpu_ns() < end;)
            for (int i = 0; i < 2000; i++)
                sum = sum * 31u + (uint32_t)i;
        atomic_fetch_add(&calls, 1);
        len = snprintf(value, sizeof(value), "%u\n", (unsigned)sum);
    } else if (!strncmp(path, "/stall", 6)) {
        if (stall())
            return -EIO;
        len = snprintf(value, sizeof(value), "resumed\n");
    } else
        len = snprintf(value, sizeof(value), "%d %d %lu\n", atomic_load(&lowest),
                       atomic_load(&highest), atomic_load(&calls));
    if ((size_t)len > size)
        len = (int)size;
    memcpy(out, value, (size_t)len);
    return len;
}
static int opened(const char *path, struct fuse_file_info *fi)
{
    (void)fi;
    return !strncmp(path, "/stallopen", 10) ? stall() : 0;
}
int main(int argc, char **argv)
{
    const char *work = getenv("QFUSE_BUSY_WORK_US"), *a = getenv("QFUSE_BUSY_NOTIFY_FD"),
               *b = getenv("QFUSE_BUSY_RESUME_FD");
    if (work)
        work_us = atol(work);
    if (a && b) {
        notify_fd = atoi(a);
        resume_fd = atoi(b);
    }
    struct fuse_operations ops = {.getattr = attributes, .open = opened, .read = data};
    return fuse_main(argc, argv, &ops, NULL);
}
