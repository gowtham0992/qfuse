# Application portability patches

Passthrough builds without a source patch using the optional directory-entry
adapter described in the [porting guide](../docs/guide/porting.md).

SSHFS builds and runs without a source change: QFuse's `fuse_session_fd()`
returns -1, and SSHFS only warns that it could not set close-on-exec on a FUSE
descriptor that does not exist here. `sshfs-qnx.patch` is an optional
optimisation applied to the pinned SSHFS 3.7.3: on QNX, directory entries that
carry complete SFTP attributes are flagged `FUSE_FILL_DIR_PLUS`, so a directory
listing can answer the stat calls that follow it. The callbacks and SFTP
protocol code remain upstream. This patch is GPL-2.0-only.

`bindfs-qnx.patch` adds `O_DIRECTORY`, wherever it is defined, when bindfs
1.18.4 opens its backing folder, for its directory-descriptor operations: on
QNX a directory opened without it cannot be used with `fchdir()` or the
`*at()` calls. Bindfs also uses the
explicit optional directory-entry adapter. This patch is GPL-2.0-or-later,
matching bindfs. Sources and license texts are fetched unchanged and hash-locked;
patches are applied to private build copies.

`exfat-qnx.patch` adds a QNX branch to the exFAT FUSE driver 1.4.0's
`libexfat/platform.h`: compiler built-ins for byte swapping and byte order. The
driver's FUSE code is unchanged. This patch is GPL-2.0-or-later, matching the
driver.

`exfat-crash-order.patch` changes the order of two pairs of writes in the exFAT
driver 1.4.0, so that a driver that dies between them leaves a volume
`exfatfsck` accepts. Shrinking a file now records the smaller size before the
cluster chain is cut; before, the chain could end before the size the entry
recorded, which `exfatfsck` 1.4.0 reports as an invalid cluster and cannot
repair. Writing a file or directory entry now writes the changed cluster bitmap
first; before, an entry could point to clusters the bitmap still called free,
which it also cannot repair. A death between the new pairs leaves clusters
marked used that nothing refers to. Both were found by
`tests/test_exfat_campaign.c` on QNX; the shrink case was reproduced under Linux
FUSE with the same driver. This patch is GPL-2.0-or-later, matching the driver,
and is offered upstream as
[relan/exfat#220](https://github.com/relan/exfat/pull/220).

`s3fs-qnx.patch` keeps two static mutexes of s3fs-fuse 1.97 alive until the
process ends: its stat cache, a static object in another file, locks them from
its destructor, and on QNX they were destroyed first, so every exit aborted.
This patch is GPL-2.0-or-later, matching s3fs-fuse.
