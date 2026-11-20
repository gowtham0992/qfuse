# Application portability patches

Passthrough builds without a source patch using the optional directory-entry
adapter described in the [porting guide](../docs/guide/porting.md).

`sshfs-qnx.patch` makes two changes to SSHFS 3.7.3. QNX skips setting
FD_CLOEXEC on the Linux FUSE transport descriptor: QFuse uses native
resource-manager IPC and has no such descriptor. And on QNX, directory entries
that carry complete SFTP attributes are flagged `FUSE_FILL_DIR_PLUS`, so a
directory listing can answer the stat calls that follow it. The callbacks and
SFTP protocol code remain upstream. This patch is GPL-2.0-only.

`bindfs-qnx.patch` selects `O_DIRECTORY` when opening bindfs 1.18.4's backing
folder on QNX, for its directory-descriptor operations. Bindfs also uses the
explicit optional directory-entry adapter. This patch is GPL-2.0-or-later,
matching bindfs. Sources and license texts are fetched unchanged and hash-locked;
patches are applied to private build copies.

`exfat-qnx.patch` adds a QNX branch to the exFAT FUSE driver 1.4.0's
`libexfat/platform.h`: compiler built-ins for byte swapping and byte order. The
driver's FUSE code is unchanged. This patch is GPL-2.0-or-later, matching the
driver.
