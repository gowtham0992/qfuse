/* SPDX-License-Identifier: MIT
 * A planted filesystem bug for test_random_ops.c --faulty. Linked into the
 * unmodified passthrough example with --wrap, it makes truncate and ftruncate
 * leave one byte when asked for a length that is 5 more than a multiple of
 * 13. QFuse itself is unchanged.
 */
#include <sys/types.h>
#include <unistd.h>
int __real_truncate(const char *path, off_t length);
int __real_ftruncate(int fd, off_t length);
int __wrap_truncate(const char *path, off_t length)
{
    return __real_truncate(path, length % 13 == 5 ? 1 : length);
}
int __wrap_ftruncate(int fd, off_t length)
{
    return __real_ftruncate(fd, length % 13 == 5 ? 1 : length);
}
