/* SPDX-License-Identifier: MIT
 * Built once per FUSE_USE_VERSION (30, 32 and 312): fuse.h maps fuse_new and
 * fuse_loop_mt to a versioned symbol for each, and libfuse 3.16 exports them
 * all. The program must link, and fuse_new must give a handle. */
#ifndef FUSE_USE_VERSION
#define FUSE_USE_VERSION 35
#endif
#include <fuse.h>
#include <errno.h>
#include <stdio.h>
static int getattr_none(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    (void)path;
    (void)st;
    (void)fi;
    return -ENOENT;
}
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct fuse_operations ops = {.getattr = getattr_none};
    char *args_v[] = {"abi", NULL};
    struct fuse_args args = FUSE_ARGS_INIT(1, args_v);
    struct fuse *f = fuse_new(&args, &ops, sizeof(ops), NULL);
    if (!f)
        return 1;
#if FUSE_USE_VERSION >= FUSE_MAKE_VERSION(3, 12)
    struct fuse_loop_config *config = fuse_loop_cfg_create();
    if (!config)
        return 2;
    fuse_loop_cfg_set_clone_fd(config, 0);
    fuse_loop_cfg_set_max_threads(config, 8);
    /* Only linked, never run: the handle is not mounted. */
    if (argc > 9)
        fuse_loop_mt(f, config);
    fuse_loop_cfg_destroy(config);
#elif FUSE_USE_VERSION >= 32
    struct fuse_loop_config config = {.clone_fd = 0, .max_idle_threads = 10};
    if (argc > 9)
        fuse_loop_mt(f, &config);
#endif
    fuse_destroy(f);
    printf("PASS library ABI: FUSE_USE_VERSION %d links fuse_new and fuse_loop_mt\n",
           FUSE_USE_VERSION);
    return 0;
}
