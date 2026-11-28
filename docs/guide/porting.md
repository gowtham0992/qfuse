# Port a high-level FUSE filesystem

Inventory the application's callbacks, helper symbols, mount options and external
dependencies first. Compare them with the [supported profile](profile.md). Start
with a read-only fixture and use native QNX clients to inspect actual data and
errors before enabling mutation.

Build and install QFuse using your own SDK. Existing build systems can query
`pkg-config fuse3 --cflags --libs` with `PKG_CONFIG_LIBDIR` set to the installed
package. Compile with the matching QNX target selector and API version 31.

The original hello example uses ordinary `fuse3` metadata. The original passthrough
example additionally selects `pkg-config fuse3 qfuse-dirent --cflags --libs`.
Its explicit optional header converts native directory entries into separately
owned records containing `d_type`; it never casts native memory to a Linux
layout. It reads the SDK's validated lstat extras and returns `DT_UNKNOWN` when
type information is unavailable. Apply the adapter only to translation units
using its documented direct-call interface.

The adapter supports opendir/readdir/closedir, dirfd, rewinddir, telldir and
seekdir. Function-pointer use, native QNX directory extras/control interfaces,
fdopendir, scandir, readdir_r and explicit 64-bit variants are outside that
adapter. Complete, flagged directory attributes map to native QNX stat extras when
requested and authorized. Partial hints fall back to ordinary entries; a flagged
null stat pointer returns EIO and unknown fill flags return ENOTSUP.

Preserve third-party licenses and keep source differences explicit. SSHFS 3.7.3
guards Linux transport-FD handling and flags complete SFTP directory attributes
for QNX stat extras. Dependency/build work and compatibility-layer code are
separate from those application source changes. Inspect
`patches/sshfs-qnx.patch` for the complete upstream delta.

Use the native probes for actual mounts and permissions. `make check` verifies
portable callback behavior only. Check error/cancellation behavior while a real
callback is held, late completion after cancellation, busy/forced detach and
remount. Multithreaded applications must make their own state safe for concurrent
callbacks. Single-thread mode preserves callback serialization.

`scripts/build-native.sh build ARCH DIR` and `install ARCH DIR DESTDIR [PREFIX]`
build the library and the two tools for one architecture with the SDK's `qcc` and
install them with the headers and pkg-config files; it is what the qnx-ports
recipe in `integration/qnx-ports` calls. Maintainer review and external builds
are independent evidence; providing a recipe alone does not establish adoption
or acceptance.

## Optional bindfs port

`make bindfs` fetches hash-locked bindfs 1.18.4, runs real SDK configuration,
and builds it with the installed package and directory adapter. It needs
Autoconf, Automake and Libtool on the Linux host. The small QNX patch selects
`O_DIRECTORY` for the backing directory descriptor. Bindfs requests FUSE API 34;
its exercised callbacks share the supported high-level operations. This does
not extend QFuse's general compatibility promise to all API 34 applications.

On QNX, after deploying the built `bindfs` executable:

```sh
qfuse-mount start /data/view -- /data/qfuse/bindfs --multithreaded -f --perms=a-w /data/backing /data/view
qfuse-mount status /data/view
qfuse-mount stop /data/view
```

This masks write permission bits in the view. It is not an export-security
boundary for root or a replacement for a read-only mount. Bindfs's own options,
unsupported callbacks and out-of-band backing changes require application-level
review before broader use.

## Optional s3fs port

`make s3fs` fetches the hash-locked [s3fs-fuse](https://github.com/s3fs-fuse/s3fs-fuse)
1.97, which presents a bucket of Amazon S3 or another S3-compatible store
(MinIO, Ceph, a cloud provider's object storage) as a directory. It is C++ and
needs libcurl, libxml2 and OpenSSL; all three come with the QNX 8.0 SDK and are
in the standard QNX 8.0 target image, so nothing else is built. Its 32 source
files compile with no change to its FUSE code. Three things differ from a
Linux build:

- `config.h` is written by the build script rather than by `./configure`.
- `-DSA_RESTART=0`: QNX has no `SA_RESTART`. s3fs sets it on its SIGUSR1,
  SIGUSR2 and SIGHUP handlers, whose signals interrupt nothing that has to be
  restarted.
- `patches/s3fs-qnx.patch` (15 added lines) keeps two static mutexes alive until the
  process ends. s3fs's stat cache, a static object in another file, locks them
  from its destructor; on QNX the mutexes were destroyed first and s3fs aborted
  on every exit with "mutex lock failed". It is a static-destruction-order bug,
  not a QNX one, and the change is portable.

On QNX, with the bucket's key pair in a file of mode 0600:

```sh
qfuse-mount start /data/bucket -- /data/qfuse/s3fs mybucket /data/bucket -f \
    -o passwd_file=/data/qfuse/passwd-s3fs -o url=https://s3.example.com -o use_path_request_style
```

s3fs keeps a temporary copy of each open file on local storage and by default
refuses to start with less free space than its upload part size allows;
`-o ensure_diskfree=16 -o multipart_size=5` suits a small partition. Extended
attributes are not provided, so its `use_xattr` option has no effect.

`test-s3fs` mounts a synthetic in-memory S3 service (`scripts/setup-s3-test.py`,
loopback only, refusing any request whose AWS Signature Version 4 does not
verify) and covers a 200,037-byte and a 12 MiB multipart object, directories,
rename, chmod, truncate, append, symlinks, removal, a clean stop on SIGTERM,
and a remount that reads everything back from the bucket. The service then
checks that it holds the expected bytes. Finally, with `QFUSE_DEADLINE=30:50`,
a priority-40 `read()` of an object the service never answers for returns
`ETIMEDOUT` after about 50 ms while another object is still read.

The same test, with `QFUSE_S3_REAL_SERVER=1`, also passes against
[SeaweedFS](https://github.com/seaweedfs/seaweedfs) 4.55, an open-source storage
system with an S3 interface, on both guests; only the deadline check is left out,
since a real server answers every object. The objects SeaweedFS holds afterwards
have the bytes the test wrote. Amazon S3 itself and MinIO have not been tried.

## Optional exFAT port

`make exfat` fetches the hash-locked [exFAT FUSE driver](https://github.com/relan/exfat)
1.4.0 and compiles it, with its `mkexfatfs` formatter, against the installed
package. The whole source change is seven lines of code: a QNX branch in the driver's
`platform.h` for byte order and byte swapping (`patches/exfat-qnx.patch`).
Nothing in the driver's FUSE code is changed. The driver is not thread-safe and
asks for single-threaded operation (`-s`); QFuse then serializes its callbacks.

The build also applies `patches/exfat-crash-order.patch`, which changes the order
of two pairs of writes so that a driver killed between them leaves a volume
`exfatfsck` can still accept. It was found by a 200-kill campaign on each guest
and does not touch the FUSE code either; `QFUSE_EXFAT_CRASH_ORDER=0` builds the
driver without it. The driver's rename is still not safe to interrupt: see
[the campaign](verification.md#exfat-kill-campaign).

On QNX, after deploying `mount.exfat-fuse` and `mkexfatfs`:

```sh
qfuse-mount start /data/card -- /data/qfuse/mount.exfat-fuse /dev/lo0 /data/card
qfuse-mount stop /data/card
```

The volume can be a block device or an image file. It was exercised with an
image file and with `/dev/lo0` from QNX's own `devb-loopback` driver, including
a volume formatted and filled by macOS, written on QNX and then checked with
macOS `fsck_exfat`. No SD card, USB stick or other physical medium has been
tested. Stop the mount gracefully before removing a medium: the driver writes
its allocation bitmap and directory entries on a clean stop, and a forced stop
or a crash can leave the volume needing a check. exFAT has no Unix ownership or
permission bits; the driver presents every file as owned by the mounting user.
